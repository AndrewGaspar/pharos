#include "pages.h"
#include <bit>
#include <algorithm>
#include <vector>
#include <cmath>
#include "core/hook.h"
#include "core/shaders.h"
#include "core/vtidx.h"
#include <d3d11_1.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
namespace aco::gi_pages {
using Microsoft::WRL::ComPtr;
namespace {
const unsigned char prep_code[]={
#include "prepare.inc"
};
const unsigned char clear_code[]={
#include "clear.inc"
};
const unsigned char verify_code[]={
#include "verify.inc"
};
const unsigned char actual_with_support[]={
#include "support.inc"
};
struct Target{
    ComPtr<ID3D11Texture3D> tex;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11ShaderResourceView> srv;
    bool create(ID3D11Device* dev,DXGI_FORMAT format=DXGI_FORMAT_R16G16B16A16_FLOAT) {
        D3D11_TEXTURE3D_DESC d{};d.Width=16;d.Height=8;d.Depth=1280;d.MipLevels=1;
        d.Format=format;d.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS;
        return SUCCEEDED(dev->CreateTexture3D(&d,nullptr,&tex))&&
               SUCCEEDED(dev->CreateUnorderedAccessView(tex.Get(),nullptr,&uav))&&
               SUCCEEDED(dev->CreateShaderResourceView(tex.Get(),nullptr,&srv));
    }
};
struct Buffer{
    ComPtr<ID3D11Buffer> gpu;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11ShaderResourceView> srv;
    bool create(ID3D11Device* dev,UINT bytes,bool raw=true,UINT misc=0) {
        D3D11_BUFFER_DESC d{};d.ByteWidth=bytes;d.BindFlags=D3D11_BIND_UNORDERED_ACCESS;
        if(!raw)d.BindFlags|=D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags=misc|(raw?UINT(D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS):0);
        if(FAILED(dev->CreateBuffer(&d,nullptr,&gpu)))return false;
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};u.ViewDimension=D3D11_UAV_DIMENSION_BUFFER;u.Buffer.NumElements=bytes/4;
        u.Format=raw?DXGI_FORMAT_R32_TYPELESS:DXGI_FORMAT_R32_UINT;u.Buffer.Flags=raw?D3D11_BUFFER_UAV_FLAG_RAW:0;
        if(FAILED(dev->CreateUnorderedAccessView(gpu.Get(),&u,&uav)))return false;
        if(raw)return true;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};sd.ViewDimension=D3D11_SRV_DIMENSION_BUFFER;sd.Format=DXGI_FORMAT_R32_UINT;sd.Buffer.NumElements=bytes/4;
        return SUCCEEDED(dev->CreateShaderResourceView(gpu.Get(),&sd,&srv));
    }
};
struct State{
    std::shared_ptr<gi_freshness::Session> gate;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11ComputeShader> prep,clear,verify,native;
    ComPtr<ID3D11Buffer> plan,b5,b6,b12,recordedSerial;
    Target support,mask,family[4];
    Buffer common,list,args,descriptor,evidence;
    std::array<ComPtr<ID3D11ShaderResourceView>,32> tiles;
};
std::atomic<std::shared_ptr<State>> active;
std::atomic<bool> watching{};
template<typename T,size_t N> struct Held{
    std::array<T*,N> v{};
    ~Held(){for(auto* p:v)if(p)p->Release();}
};
struct Window{
    ComPtr<ID3D11Buffer> buf;
    UINT first{},length{},bytes{};
    Window(ID3D11DeviceContext1* c,UINT slot){c->CSGetConstantBuffers1(slot,1,&buf,&first,&length);
        if(buf){D3D11_BUFFER_DESC d{};buf->GetDesc(&d);bytes=d.ByteWidth;}}
    bool covers(UINT n)const{return buf&&uint64_t(length)*16>=n&&uint64_t(first)*16+n<=bytes;}
};
#define GI_CALL(c,method) orig<void STDMETHODCALLTYPE(ID3D11DeviceContext*,decltype_args_##method)>(c,vt::Context_##method)
#define decltype_args_CSSetShader ID3D11ComputeShader*,ID3D11ClassInstance*const*,UINT
#define decltype_args_CSSetConstantBuffers UINT,UINT,ID3D11Buffer*const*
#define decltype_args_CSSetShaderResources UINT,UINT,ID3D11ShaderResourceView*const*
#define decltype_args_CSSetUnorderedAccessViews UINT,UINT,ID3D11UnorderedAccessView*const*,const UINT*
#define decltype_args_Dispatch UINT,UINT,UINT
#define decltype_args_DispatchIndirect ID3D11Buffer*,UINT
#define decltype_args_CopyResource ID3D11Resource*,ID3D11Resource*
#define decltype_args_ClearUnorderedAccessViewUint ID3D11UnorderedAccessView*,const UINT*
#define decltype_args_ClearUnorderedAccessViewFloat ID3D11UnorderedAccessView*,const FLOAT*
void restore(ID3D11DeviceContext1* c,UINT slot,const Window& w){
    if(!w.buf||(!w.first&&uint64_t(w.length)*16>=w.bytes))GI_CALL(c,CSSetConstantBuffers)(c,slot,1,w.buf.GetAddressOf());
    else orig<void STDMETHODCALLTYPE(ID3D11DeviceContext1*,UINT,UINT,ID3D11Buffer*const*,const UINT*,const UINT*)>(c,vt::Context1_CSSetConstantBuffers1)(c,slot,1,w.buf.GetAddressOf(),&w.first,&w.length);
}
bool buffer_view(ID3D11ShaderResourceView* view,UINT stride,DXGI_FORMAT format){
    if(!view)return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};view->GetDesc(&sd);
    if(sd.Format!=format || (sd.ViewDimension!=D3D11_SRV_DIMENSION_BUFFER && sd.ViewDimension!=D3D11_SRV_DIMENSION_BUFFEREX) ||
       (sd.ViewDimension==D3D11_SRV_DIMENSION_BUFFEREX && sd.BufferEx.Flags) || !sd.Buffer.NumElements)return false;
    ComPtr<ID3D11Resource> resource;view->GetResource(&resource);
    ComPtr<ID3D11Buffer> buffer;if(FAILED(resource.As(&buffer)))return false;
    D3D11_BUFFER_DESC desc{};buffer->GetDesc(&desc);
    if(format==DXGI_FORMAT_UNKNOWN && (desc.StructureByteStride!=stride || !(desc.MiscFlags&D3D11_RESOURCE_MISC_BUFFER_STRUCTURED)))return false;
    return (uint64_t(sd.Buffer.FirstElement)+sd.Buffer.NumElements)*stride<=desc.ByteWidth;
}
bool indirection(ID3D11ShaderResourceView* view){
    if(!view)return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};view->GetDesc(&d);
    if(d.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE3D||d.Format!=DXGI_FORMAT_R32_UINT||d.Texture3D.MostDetailedMip!=0||!d.Texture3D.MipLevels)return false;
    ComPtr<ID3D11Resource> resource;view->GetResource(&resource);
    ComPtr<ID3D11Texture3D> texture;if(FAILED(resource.As(&texture)))return false;
    D3D11_TEXTURE3D_DESC t{};texture->GetDesc(&t);
    return t.Width&&t.Height&&t.Depth&&(t.Format==d.Format||t.Format==DXGI_FORMAT_R32_TYPELESS);
}
bool atlas(ID3D11UnorderedAccessView* view,ID3D11Texture3D** identity){
    if(!view)return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC d{};view->GetDesc(&d);
    if(d.ViewDimension!=D3D11_UAV_DIMENSION_TEXTURE3D||d.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT||
       d.Texture3D.MipSlice||d.Texture3D.FirstWSlice||(d.Texture3D.WSize!=330&&d.Texture3D.WSize!=UINT(-1)))return false;
    ComPtr<ID3D11Resource> resource;view->GetResource(&resource);
    ComPtr<ID3D11Texture3D> texture;if(FAILED(resource.As(&texture)))return false;
    D3D11_TEXTURE3D_DESC t{};texture->GetDesc(&t);
    if(FAILED(texture.CopyTo(identity)))return false;
    return t.Width==64&&t.Height==64&&t.Depth==330&&(t.Format==d.Format||t.Format==DXGI_FORMAT_R16G16B16A16_TYPELESS);
}
bool constant(ID3D11Device* dev,UINT bytes,ID3D11Buffer** out){
    D3D11_BUFFER_DESC b{};b.ByteWidth=bytes;b.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    std::vector<UINT> zero(bytes/4);D3D11_SUBRESOURCE_DATA initial{};initial.pSysMem=zero.data();
    return SUCCEEDED(dev->CreateBuffer(&b,&initial,out));
}
bool validate_plan(const Input& p){
    const unsigned n=p.rows[0][0];
    if(!n)return true;
    if(n>256||p.rows[0][1]!=511||p.rows[0][2]||p.rows[0][3]!=5||
       p.rows[425][0]!=16 || p.rows[425][1]!=8 || p.rows[425][2]!=1280 || p.rows[425][3]!=0x47494c32)return false;
    std::array<bool,256> seen{};
    auto entry=[&](unsigned slot){return p.rows[297+slot/4][slot%4];};
    for(unsigned slot=0;slot<512;slot++){
        unsigned ref=entry(slot);if(!ref)continue;
        if(ref>n||seen[ref-1])return false;
        seen[ref-1]=true;
    }
    for(unsigned i=0;i<n;i++){
        if(!seen[i])return false;
        auto key=p.rows[41+i];unsigned hash=(2166136261u^key[3])*16777619u;
        if(key[3]>=5)return false;
        for(unsigned axis=0;axis<3;axis++){
            int32_t v=std::bit_cast<int32_t>(key[axis]);
            if(v< -1000000||v>1000000)return false;
            hash=(hash^key[axis])*16777619u;
        }
        bool found=false;
        for(unsigned probe=0;probe<16;probe++){
            unsigned ref=entry((hash+probe)&511);
            if(!ref)break;
            if(!memcmp(p.rows[41+ref-1],key,16)){found=ref==i+1;break;}
        }
        if(!found)return false;
    }
    return true;
}
void bind_bank(ID3D11DeviceContext1* c,ID3D11Buffer* buf,UINT bank){
    UINT first=48*bank,count=48;
    orig<void STDMETHODCALLTYPE(ID3D11DeviceContext1*,UINT,UINT,ID3D11Buffer*const*,const UINT*,const UINT*)>
        (c,vt::Context1_CSSetConstantBuffers1)(c,5,1,&buf,&first,&count);
}
}
bool enabled(){return watching.load(std::memory_order_relaxed);}
void stop(){
    watching.store(false);
    auto previous=active.exchange({});
    if(previous)previous->gate->retire();
}
bool open(ID3D11DeviceContext* c){
    stop();
    auto s=std::make_shared<State>();s->gate=gi_freshness::Session::create(c);
    if(!s->gate)return false;
    c->GetDevice(&s->device);auto* d=s->device.Get();
    D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
    if(FAILED(d->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS,&options,sizeof(options)))||!options.ConstantBufferOffsetting)return false;
    if(FAILED(d->CreateComputeShader(actual_with_support,sizeof(actual_with_support),nullptr,&s->native))||
       FAILED(d->CreateComputeShader(prep_code,sizeof(prep_code),nullptr,&s->prep))||
       FAILED(d->CreateComputeShader(clear_code,sizeof(clear_code),nullptr,&s->clear))||
       FAILED(d->CreateComputeShader(verify_code,sizeof(verify_code),nullptr,&s->verify)))return false;
    if(!s->common.create(d,32*768)||!s->list.create(d,256*8*4,false)||
       !s->args.create(d,32+32*16,true,D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS)||
       !s->descriptor.create(d,sizeof(Input))||!s->evidence.create(d,16)||
       !constant(d,32*768,&s->b5)||!constant(d,256,&s->b6)||!constant(d,sizeof(Input),&s->b12)||
       !constant(d,sizeof(Input),&s->plan)||!constant(d,16,&s->recordedSerial)||
       !s->support.create(d,DXGI_FORMAT_R32_UINT)||!s->mask.create(d,DXGI_FORMAT_R32_UINT))return false;
    for(auto& t:s->family)if(!t.create(d))return false;
    for(UINT i=0;i<s->tiles.size();i++){
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};v.Format=DXGI_FORMAT_R32_UINT;v.ViewDimension=D3D11_SRV_DIMENSION_BUFFER;
        v.Buffer.FirstElement=i*64;v.Buffer.NumElements=64;
        if(FAILED(d->CreateShaderResourceView(s->list.gpu.Get(),&v,&s->tiles[i])))return false;
    }
    active.store(s);watching.store(true);return true;
}
bool set_plan(ID3D11DeviceContext* c,const Input& p){
    auto s=active.load();if(!s||!c||c->GetType()!=D3D11_DEVICE_CONTEXT_IMMEDIATE)return false;
    ComPtr<ID3D11Device> d;c->GetDevice(&d);if(d.Get()!=s->device.Get())return false;
    bool ok=validate_plan(p);
    static const Input empty{};
    orig<void STDMETHODCALLTYPE(ID3D11DeviceContext*,ID3D11Resource*,UINT,const D3D11_BOX*,const void*,UINT,UINT)>
        (c,vt::Context_UpdateSubresource)(c,s->plan.Get(),0,nullptr,ok?&p:&empty,0,0);
    return ok;
}
gi_freshness::Exposure expose(uint64_t tick,uint64_t serial,unsigned face,bool selected){
    auto s=active.load();
    return s?s->gate->expose(tick,serial,face,selected):gi_freshness::Exposure{};
}
bool bindings(ID3D11Buffer** cb,ID3D11ShaderResourceView** four,ID3D11ShaderResourceView** mask,ID3D11Buffer** gate){
    auto s=active.load();if(!s||!cb||!four||!mask||!gate)return false;
    *gate=s->gate->lookup_gate();if(!*gate)return false;(*gate)->AddRef();
    s->mask.srv.CopyTo(mask);
    s->b12.CopyTo(cb);for(unsigned i=0;i<4;i++)s->family[i].srv.CopyTo(four+i);
    return true;
}
void issue(ID3D11DeviceContext* c,UINT off,uint64_t serial){
    if(off||!enabled())return;
    ComPtr<ID3D11ComputeShader> cs;Held<ID3D11ClassInstance,D3D11_SHADER_MAX_INTERFACES> classes;UINT count=classes.v.size();
    c->CSGetShader(&cs,classes.v.data(),&count);if(shader_hash(cs.Get())!=0xd0a48808406afa1bULL)return;
    auto s=active.load();if(!s)return;
    s->gate->invalidate(c);
    if(!serial||count)return;
    const auto* owner=shader_info(cs.Get());
    constexpr unsigned char signature[]={0x1b,0xfa,0x6a,0x40,0x08,0x88,0xa4,0xd0,0x3f,0xb3,0x00,0x10,0xb6,0x60,0x3a,0xa0};
    if(!owner||owner->kind!=ShaderKind::CS||owner->bytecode.size()!=32968||
       memcmp(owner->bytecode.data(),"DXBC",4)||memcmp(owner->bytecode.data()+4,signature,sizeof(signature)))return;
    ComPtr<ID3D11DeviceContext1> c1;if(FAILED(c->QueryInterface(IID_PPV_ARGS(&c1))))return;
    ComPtr<ID3D11Device> device;c->GetDevice(&device);if(device.Get()!=s->device.Get())return;
    Window frame(c1.Get(),0),common(c1.Get(),5),tileConstants(c1.Get(),6),plan(c1.Get(),7),request(c1.Get(),8),tag(c1.Get(),9);
    Held<ID3D11ShaderResourceView,6> in;c->CSGetShaderResources(90,6,in.v.data());
    if(!frame.covers(149*16)||!common.covers(648)||!tileConstants.covers(164)||!indirection(in.v[0])||
       !buffer_view(in.v[1],4,DXGI_FORMAT_R32_UINT)||!buffer_view(in.v[3],4,DXGI_FORMAT_R32_UINT)||
       !buffer_view(in.v[4],4,DXGI_FORMAT_R32_UINT)||!buffer_view(in.v[5],136,DXGI_FORMAT_UNKNOWN))return;
    Held<ID3D11ShaderResourceView,4> history;c->CSGetShaderResources(86,4,history.v.data());
    Held<ID3D11ShaderResourceView,5> scratch;c->CSGetShaderResources(110,5,scratch.v.data());
    Held<ID3D11UnorderedAccessView,5> game;c->CSGetUnorderedAccessViews(0,5,game.v.data());
    Held<ID3D11Texture3D,4> identities;
    for(UINT i=0;i<4;i++){
        if(!atlas(game.v[i],&identities.v[i]))return;
        for(UINT j=0;j<i;j++)if(identities.v[i]==identities.v[j])return;
    }
    auto cs_set=GI_CALL(c,CSSetShader);auto uav=GI_CALL(c,CSSetUnorderedAccessViews);
    auto srv=GI_CALL(c,CSSetShaderResources);auto cb=GI_CALL(c,CSSetConstantBuffers);
    auto indirect=GI_CALL(c,DispatchIndirect);auto copy=GI_CALL(c,CopyResource);
    ID3D11UnorderedAccessView* none_u[5]{};ID3D11ShaderResourceView* none_s[5]{};
    const UINT words[4]={UINT(serial),UINT(serial>>32),0,0};
    orig<void STDMETHODCALLTYPE(ID3D11DeviceContext*,ID3D11Resource*,UINT,const D3D11_BOX*,const void*,UINT,UINT)>
        (c,vt::Context_UpdateSubresource)(c,s->recordedSerial.Get(),0,nullptr,words,0,0);
    ID3D11Buffer* current[]={s->plan.Get(),s->gate->request(),s->recordedSerial.Get()};
    cb(c,7,3,current);
    ID3D11UnorderedAccessView* prep[]={s->common.uav.Get(),s->list.uav.Get(),s->args.uav.Get(),s->evidence.uav.Get(),s->descriptor.uav.Get()};
    cs_set(c,s->prep.Get(),nullptr,0);uav(c,0,5,prep,nullptr);GI_CALL(c,Dispatch)(c,1,1,1);
    uav(c,0,5,none_u,nullptr);
    copy(c,s->b12.Get(),s->descriptor.gpu.Get());copy(c,s->b5.Get(),s->common.gpu.Get());
    cb(c,7,1,s->b12.GetAddressOf());
    ID3D11UnorderedAccessView* clearTargets[]={s->support.uav.Get(),s->mask.uav.Get()};
    cs_set(c,s->clear.Get(),nullptr,0);uav(c,0,2,clearTargets,nullptr);indirect(c,s->args.gpu.Get(),0);
    uav(c,0,5,none_u,nullptr);
    ID3D11UnorderedAccessView* outputs[]={s->family[0].uav.Get(),s->family[1].uav.Get(),s->family[2].uav.Get(),s->family[3].uav.Get(),s->support.uav.Get()};
    cb(c,6,1,s->b6.GetAddressOf());srv(c,86,4,none_s);cs_set(c,s->native.Get(),nullptr,0);uav(c,0,5,outputs,nullptr);
    for(UINT bank=0;bank<32;bank++){
        bind_bank(c1.Get(),s->b5.Get(),bank);srv(c,91,1,s->tiles[bank].GetAddressOf());
        indirect(c,s->args.gpu.Get(),32+16*bank);
    }
    uav(c,0,5,none_u,nullptr);srv(c,86,4,history.v.data());srv(c,91,1,&in.v[1]);
    ID3D11ShaderResourceView* source[]={s->family[0].srv.Get(),s->family[1].srv.Get(),s->family[2].srv.Get(),s->family[3].srv.Get(),s->support.srv.Get()};
    srv(c,110,5,source);ID3D11UnorderedAccessView* verify[]={s->mask.uav.Get(),s->evidence.uav.Get()};
    cs_set(c,s->verify.Get(),nullptr,0);uav(c,0,2,verify,nullptr);indirect(c,s->args.gpu.Get(),16);
    uav(c,0,5,none_u,nullptr);srv(c,110,5,scratch.v.data());
    restore(c1.Get(),5,common);restore(c1.Get(),6,tileConstants);restore(c1.Get(),7,plan);restore(c1.Get(),8,request);restore(c1.Get(),9,tag);
    uav(c,0,5,game.v.data(),nullptr);cs_set(c,cs.Get(),classes.v.data(),count);
    s->gate->publish(c,serial,s->evidence.gpu.Get(),0);

}
#undef GI_CALL
}
