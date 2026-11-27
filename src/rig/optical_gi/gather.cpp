#include "gather.h"
#include "level_demand.h"
#include "rig/lighting.h"
#include "rig/capture.h"
#include <algorithm>
#include <utility>
#include "core/hook.h"
#include "core/shaders.h"
#include "core/vtidx.h"
#include <d3d11_1.h>
#include <wrl/client.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>

namespace aco::rig::gi_gather {
using Microsoft::WRL::ComPtr;
namespace {
constexpr unsigned slots=32768, lensStride=672, tableHead=256+32*lensStride;
constexpr unsigned resultBytes=tableHead+8*5*slots;
struct Cascade {
    float center[4],half[4],step_bias[4],phase[4],uncertainty[4];
};
struct Lens {
    uint32_t first,count,pad[2];
    Cascade cascades[8];
};
static_assert(sizeof(Cascade)==80&&sizeof(Lens)==656);
namespace adaptive=aco::gi_pages::adaptive;
constexpr uint64_t owning_ps=0xe948a59a388e3249ULL,owning_vs=0x54e2e51b6cb8fc89ULL;
constexpr unsigned char code[]={
#include "demand.inc"
};
struct State {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11ComputeShader> compute;
    ComPtr<ID3D11Buffer> result,arguments,selection;
    struct Readback {
        ComPtr<ID3D11Buffer> staging;
        uint64_t serial=0;
        Vec reference{};
    };
    std::array<Readback,3> ring{};
    uint64_t submitted_serial=0,consumed_serial=0;
    ComPtr<ID3D11UnorderedAccessView> uav;
    unsigned lenses=0,submitted=0;
    Vec reference{};
    bool planning=false; // immediate-context capture thread
};
std::atomic<std::shared_ptr<State>> current;

struct Exposure {
    unsigned selector[4]{};
    float stock_eye[4]{},stock_forward[4]{},optical_eye[4]{},optical_forward[4]{},reference[4]{};
};
static_assert(sizeof(Exposure)==96);
void set4(float v[4],Vec p,float w=0) {v[0]=p.x;v[1]=p.y;v[2]=p.z;v[3]=w;}
bool usable(Vec v){return std::isfinite(v.x)&&std::isfinite(v.y)&&std::isfinite(v.z);}
bool direction(Vec v){return usable(v)&&std::abs(v.dot(v)-1)<.002f;}
bool focal(float v){return std::isfinite(v)&&v>.01f&&v<100.f;}

#define GCALL(c,method,...) orig<void STDMETHODCALLTYPE(ID3D11DeviceContext*,__VA_ARGS__)>(c,vt::Context_##method)
bool immediate(ID3D11DeviceContext* ctx,State& s) {
    if(!ctx||ctx->GetType()!=D3D11_DEVICE_CONTEXT_IMMEDIATE)return false;
    ComPtr<ID3D11Device> dev;ctx->GetDevice(&dev);return dev.Get()==s.device.Get();
}
void update(ID3D11DeviceContext* c,ID3D11Buffer* b,const void* value) {
    GCALL(c,UpdateSubresource,ID3D11Resource*,UINT,const D3D11_BOX*,const void*,UINT,UINT)(c,b,0,nullptr,value,0,0);
}
void disable(ID3D11DeviceContext* c,State& s){
    const UINT no[4]{};update(c,s.arguments.Get(),no);
}
struct Window {
    ComPtr<ID3D11Buffer> buffer;UINT first{},length{},bytes{};
    Window(ID3D11DeviceContext1* c,UINT slot,bool pixel) {
        if(pixel)c->PSGetConstantBuffers1(slot,1,&buffer,&first,&length);
        else c->CSGetConstantBuffers1(slot,1,&buffer,&first,&length);
        if(buffer){D3D11_BUFFER_DESC d{};buffer->GetDesc(&d);bytes=d.ByteWidth;}
    }
    bool covers(UINT n)const{return buffer && uint64_t(length)*16>=n && uint64_t(first)*16+n<=bytes;}
    void bind(ID3D11DeviceContext1* c,UINT slot)const {
        if(!buffer||(!first&&uint64_t(length)*16>=bytes))
            GCALL(c,CSSetConstantBuffers,UINT,UINT,ID3D11Buffer*const*)(c,slot,1,buffer.GetAddressOf());
        else orig<void STDMETHODCALLTYPE(ID3D11DeviceContext1*,UINT,UINT,ID3D11Buffer*const*,const UINT*,const UINT*)>(c,vt::Context1_CSSetConstantBuffers1)(c,slot,1,buffer.GetAddressOf(),&first,&length);
    }
};
bool texture(ID3D11ShaderResourceView* view,DXGI_FORMAT format,UINT& w,UINT& h){
    if(!view)return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC v{};view->GetDesc(&v);
    if(v.Format!=format||v.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE2D||v.Texture2D.MostDetailedMip)return false;
    ComPtr<ID3D11Resource> r;view->GetResource(&r);ComPtr<ID3D11Texture2D> t;
    if(FAILED(r.As(&t)))return false;
    D3D11_TEXTURE2D_DESC d{};t->GetDesc(&d);w=d.Width;h=d.Height;
    return d.ArraySize==1&&d.SampleDesc.Count==1;
}
bool atlas(ID3D11ShaderResourceView* view,UINT& w,UINT& h,UINT& z){
    if(!view)return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};view->GetDesc(&desc);
    if(desc.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE3D||desc.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT||desc.Texture3D.MostDetailedMip)return false;
    ComPtr<ID3D11Resource> r;view->GetResource(&r);ComPtr<ID3D11Texture3D> tex;if(FAILED(r.As(&tex)))return false;
    D3D11_TEXTURE3D_DESC td{};tex->GetDesc(&td);w=td.Width;h=td.Height;z=td.Depth;return true;
}
void run(ID3D11DeviceContext1* c,State& s,ID3D11ShaderResourceView* const* views,const Window& b0,const Window& b1){
    ComPtr<ID3D11ComputeShader> previous;
    ID3D11ClassInstance* instances[D3D11_SHADER_MAX_INTERFACES]{};
    UINT n=D3D11_SHADER_MAX_INTERFACES;c->CSGetShader(&previous,instances,&n);
    Window saved0(c,8,false),saved1(c,9,false),saved2(c,10,false);
    ID3D11ShaderResourceView* saved_views[3]{};c->CSGetShaderResources(116,3,saved_views);
    ComPtr<ID3D11UnorderedAccessView> saved_uav;c->CSGetUnorderedAccessViews(6,1,&saved_uav);
    const UINT keep=UINT(-1);
    auto shader=GCALL(c,CSSetShader,ID3D11ComputeShader*,ID3D11ClassInstance*const*,UINT);
    auto resources=GCALL(c,CSSetShaderResources,UINT,UINT,ID3D11ShaderResourceView*const*);
    auto uav=GCALL(c,CSSetUnorderedAccessViews,UINT,UINT,ID3D11UnorderedAccessView*const*,const UINT*);
    shader(c,s.compute.Get(),nullptr,0);b0.bind(c,8);b1.bind(c,9);
    GCALL(c,CSSetConstantBuffers,UINT,UINT,ID3D11Buffer*const*)(c,10,1,s.selection.GetAddressOf());
    resources(c,116,3,views);uav(c,6,1,s.uav.GetAddressOf(),&keep);
    GCALL(c,DispatchIndirect,ID3D11Buffer*,UINT)(c,s.arguments.Get(),0);
    uav(c,6,1,saved_uav.GetAddressOf(),&keep);resources(c,116,3,saved_views);
    saved0.bind(c,8);saved1.bind(c,9);saved2.bind(c,10);
    shader(c,previous.Get(),instances,n);
    for(auto* p:saved_views)if(p)p->Release();
    for(UINT i=0;i<n;++i)if(instances[i])instances[i]->Release();
}
}
bool open(ID3D11Device* d,unsigned lenses) {
    stop();
    if(!d||!lenses||lenses>32)return false;
    auto s=std::make_shared<State>();s->device=d;s->lenses=lenses;
    if(FAILED(d->CreateComputeShader(code,sizeof(code),nullptr,&s->compute)))return false;
    D3D11_BUFFER_DESC b{};b.ByteWidth=resultBytes;b.BindFlags=D3D11_BIND_UNORDERED_ACCESS;b.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if(FAILED(d->CreateBuffer(&b,nullptr,&s->result)))return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC v{};v.Format=DXGI_FORMAT_R32_TYPELESS;v.ViewDimension=D3D11_UAV_DIMENSION_BUFFER;
    v.Buffer.NumElements=resultBytes/4;v.Buffer.Flags=D3D11_BUFFER_UAV_FLAG_RAW;
    if(FAILED(d->CreateUnorderedAccessView(s->result.Get(),&v,&s->uav)))return false;
    b.BindFlags=0;b.MiscFlags=0;b.Usage=D3D11_USAGE_STAGING;b.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    for(auto& slot:s->ring)if(FAILED(d->CreateBuffer(&b,nullptr,&slot.staging)))return false;
    b={};b.ByteWidth=16;b.MiscFlags=D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    const UINT zero[4]{};D3D11_SUBRESOURCE_DATA initial{};initial.pSysMem=zero;
    if(FAILED(d->CreateBuffer(&b,&initial,&s->arguments)))return false;
    b.BindFlags=D3D11_BIND_CONSTANT_BUFFER;b.MiscFlags=0;b.ByteWidth=sizeof(Exposure);Exposure noExposure{};initial.pSysMem=&noExposure;
    if(FAILED(d->CreateBuffer(&b,&initial,&s->selection)))return false;
    current.store(std::move(s));return true;
}
void stop(){
    auto s=current.exchange(nullptr);
    if(s&&s->planning){
        ComPtr<ID3D11DeviceContext> c;s->device->GetImmediateContext(&c);
        if(c)disable(c.Get(),*s);
    }
}
bool enabled(){return bool(current.load());}
bool start(ID3D11DeviceContext* c){
    auto s=current.load();if(!s||!immediate(c,*s))return false;
    disable(c,*s);
    s->planning=false;
    if(std::none_of(s->ring.begin(),s->ring.end(),[](const auto& r){return !r.serial;}))return false;
    const UINT zero[4]{};
    GCALL(c,ClearUnorderedAccessViewUint,ID3D11UnorderedAccessView*,const UINT*)(c,s->uav.Get(),zero);
    s->planning=true;s->submitted=0;return true;
}
bool lens(ID3D11DeviceContext* c,unsigned idx,const LightingCamera& source,const View& optic){
    auto s=current.load();if(!s||!immediate(c,*s))return false;
    if(!s->planning||idx!=s->submitted||idx>=s->lenses||
       !usable(source.position)||!direction(source.axis[2])||!usable(optic.pose.p)||!optic.pose.q.unit()||
       !focal(source.sx)||!focal(source.sy)||!focal(optic.sx)||!focal(optic.sy)){
        disable(c,*s);s->planning=false;return false;
    }
    if(!idx)s->reference=optic.pose.p;
    Exposure ctl{};ctl.selector[0]=idx;ctl.selector[1]=s->lenses;
    set4(ctl.stock_eye,source.position,source.sx);set4(ctl.stock_forward,source.axis[2]*(-1),source.sy);
    set4(ctl.optical_eye,optic.pose.p,optic.sx);set4(ctl.optical_forward,optic.pose.q.rotate({0,0,1}),optic.sy);
    set4(ctl.reference,s->reference);
    const UINT groups[4]={32,18,1,0};update(c,s->selection.Get(),&ctl);update(c,s->arguments.Get(),groups);
    ++s->submitted;return true;
}
void off(ID3D11DeviceContext* c){auto s=current.load();if(s&&immediate(c,*s))disable(c,*s);}
void draw(ID3D11DeviceContext* base,unsigned offset){
    if(!base||offset)return;
    auto s=current.load();if(!s)return;
    ComPtr<ID3D11PixelShader> ps;base->PSGetShader(&ps,nullptr,nullptr);
    if(shader_hash(ps.Get())!=owning_ps)return;
    ComPtr<ID3D11VertexShader> vs;base->VSGetShader(&vs,nullptr,nullptr);
    if(shader_hash(vs.Get())!=owning_vs)return;
    ComPtr<ID3D11Device> d;base->GetDevice(&d);if(d.Get()!=s->device.Get())return;
    ComPtr<ID3D11DeviceContext1> c;if(FAILED(base->QueryInterface(IID_PPV_ARGS(&c))))return;
    Window b0(c.Get(),0,true),b1(c.Get(),1,true);
    if(!b0.covers(149*16)||!b1.covers(61*16))return;
    ComPtr<ID3D11ShaderResourceView> depth,material;
    c->PSGetShaderResources(29,1,&depth);c->PSGetShaderResources(24,1,&material);
    UINT w,h,mw,mh;if(!texture(depth.Get(),DXGI_FORMAT_R32_FLOAT,w,h)||!texture(material.Get(),DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,mw,mh)||w!=mw||h!=mh)return;
    D3D11_VIEWPORT vp{};UINT n=1;c->RSGetViewports(&n,&vp);
    if(n!=1||vp.TopLeftX!=0||vp.TopLeftY!=0||vp.Width!=w||vp.Height!=h)return;
    ComPtr<ID3D11ShaderResourceView> first;
    UINT aw=0,ah=0,ad=0;
    for(unsigned slot=35;slot<=38;++slot){
        ComPtr<ID3D11ShaderResourceView> v;c->PSGetShaderResources(slot,1,&v);UINT tw,th,tz;
        if(!atlas(v.Get(),tw,th,tz))return;
        if(slot==35){aw=tw;ah=th;ad=tz;first=v;}
        else if(tw!=aw||th!=ah||tz!=ad)return;
    }
    ID3D11ShaderResourceView* views[]={depth.Get(),material.Get(),first.Get()};run(c.Get(),*s,views,b0,b1);
}
void submit(ID3D11DeviceContext* c){
    auto s=current.load();if(!s||!immediate(c,*s))return;
    disable(c,*s);if(!s->planning)return;s->planning=false;
    if(s->submitted!=s->lenses)return;
    for(auto& slot:s->ring){
        if(slot.serial)continue;
        GCALL(c,CopyResource,ID3D11Resource*,ID3D11Resource*)(c,slot.staging.Get(),s->result.Get());
        slot.reference=s->reference;
        slot.serial=++s->submitted_serial;
        return;
    }
}

bool poll(ID3D11DeviceContext* c,std::vector<Page>& pages){
    pages.clear();
    auto s=current.load();if(!s||!immediate(c,*s))return false;
    struct Unmap {
        ID3D11DeviceContext* c;
        ID3D11Resource* r{};
        void close(){if(r){GCALL(c,Unmap,ID3D11Resource*,UINT)(c,r,0);r=nullptr;}}
        ~Unmap(){close();}
    } guard{c};
    const auto map_read=orig<HRESULT STDMETHODCALLTYPE(ID3D11DeviceContext*,ID3D11Resource*,UINT,D3D11_MAP,UINT,D3D11_MAPPED_SUBRESOURCE*)>(c,vt::Context_Map);
    D3D11_MAPPED_SUBRESOURCE map{};
    uint64_t newest=s->consumed_serial;
    Vec anchor{};
    for(auto& slot:s->ring){
        if(!slot.serial)continue;
        D3D11_MAPPED_SUBRESOURCE ready{};
        HRESULT hr=map_read(c,slot.staging.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&ready);
        if(hr==DXGI_ERROR_WAS_STILL_DRAWING)continue;
        const uint64_t serial=std::exchange(slot.serial,0);
        if(FAILED(hr)){
            if(serial>newest){guard.close();newest=serial;}
            continue;
        }
        if(serial<=newest){GCALL(c,Unmap,ID3D11Resource*,UINT)(c,slot.staging.Get(),0);continue;}
        guard.close();
        guard.r=slot.staging.Get();newest=serial;
        map=ready;anchor=slot.reference;
    }
    s->consumed_serial=newest;
    if(!guard.r)return false;
    const auto* raw=static_cast<const unsigned char*>(map.pData);
    auto word=[raw](size_t offset){uint32_t i;std::memcpy(&i,raw+offset,4);return i;};
    if(word(0))return false;
    std::vector<Lens> lenses(s->lenses);
    for(unsigned i=0;i<s->lenses;++i){
        const unsigned header=256+i*lensStride;
        if(word(header)!=0x47333931||word(header+4)!=1||word(header+8))return false;
        std::memcpy(&lenses[i],raw+header+16,sizeof(Lens));
        if(lenses[i].first||lenses[i].count!=5)return false;
    }
    std::array<adaptive::LevelHistogram,5> levels{};
    const float reference[]={anchor.x,anchor.y,anchor.z};
    // Descriptors must refer to the same physical grid across all optical views.
    for(unsigned i=0;i<5;i++){
        const auto& grid=lenses.front().cascades[i];
        for(unsigned k=0;k<3;k++){
            const float step=grid.step_bias[k],phase=grid.phase[k];
            if(!std::isfinite(phase)||!std::isfinite(step)||step<=0||phase<0||phase>=step)return false;
            float anchor=std::floor((reference[k]-phase)/(6*step));
            if(!std::isfinite(anchor)||std::abs(anchor)>1000000)return false;
            levels[i].anchor[k]=int(anchor);
            for(const auto& l:lenses){const auto& box=l.cascades[i];
                if(std::abs(box.step_bias[k]-step)>step*.00001f||std::abs(box.phase[k]-phase)>step*.00001f||
                   !std::isfinite(box.center[k])||!std::isfinite(box.uncertainty[k])||box.uncertainty[k]<0||
                   !std::isfinite(box.half[k])||box.half[k]<=0)return false;}
        }
        levels[i].samples=word(32+4*i);
    }
    // Finish the bounded readback before sorting CPU-owned addresses.
    std::vector<adaptive::Entry> table(5*slots);std::memcpy(table.data(),raw+tableHead,table.size()*sizeof(adaptive::Entry));
    guard.close();
    for(unsigned i=0;i<5;i++){
        levels[i].table=std::span<const adaptive::Entry>(table).subspan(i*slots,slots);
    }
    auto selected=adaptive::select_levels(levels,adaptive::page_budget);if(!selected.complete)return false;
    for(const auto& entry:selected.pages){Page page{};page.level=entry.level;
        std::copy(entry.key.begin(),entry.key.end(),page.key);pages.push_back(page);}
    return true;
}
}
