#include "freshness.h"
#include "core/hook.h"
#include "core/vtidx.h"
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <utility>

namespace aco::gi_freshness {
using Microsoft::WRL::ComPtr;
namespace {
using Context=ID3D11DeviceContext;
using Words=std::array<UINT,8>;
using Update=void STDMETHODCALLTYPE(Context*,ID3D11Resource*,UINT,const D3D11_BOX*,const void*,UINT,UINT);
using Copy=void STDMETHODCALLTYPE(Context*,ID3D11Resource*,ID3D11Resource*);
using CopyRange=void STDMETHODCALLTYPE(Context*,ID3D11Resource*,UINT,UINT,UINT,UINT,ID3D11Resource*,UINT,const D3D11_BOX*);
using SetShader=void STDMETHODCALLTYPE(Context*,ID3D11ComputeShader*,ID3D11ClassInstance*const*,UINT);
using SetUavs=void STDMETHODCALLTYPE(Context*,UINT,UINT,ID3D11UnorderedAccessView*const*,const UINT*);
using Dispatch=void STDMETHODCALLTYPE(Context*,UINT,UINT,UINT);
constexpr unsigned char code[]={
#include "gate.inc"
};
D3D11_BOX range(UINT offset,UINT size){return {offset,0,0,offset+size,1,1};}
bool same_device(ID3D11DeviceChild* a,ID3D11Device* d){
    ComPtr<ID3D11Device> owner;if(a)a->GetDevice(&owner);return d&&owner.Get()==d;
}
bool buffer(ID3D11Device* dev,UINT bytes,UINT bind,ID3D11Buffer** out,ID3D11UnorderedAccessView** uav=nullptr){
    const Words zero[2]{};D3D11_BUFFER_DESC d{};d.ByteWidth=bytes;d.BindFlags=bind;
    if(uav)d.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_SUBRESOURCE_DATA init{};init.pSysMem=zero;
    if(bytes>sizeof(zero)||FAILED(dev->CreateBuffer(&d,&init,out)))return false;
    if(!uav)return true;
    D3D11_UNORDERED_ACCESS_VIEW_DESC v{};v.Format=DXGI_FORMAT_R32_TYPELESS;v.ViewDimension=D3D11_UAV_DIMENSION_BUFFER;
    v.Buffer.NumElements=bytes/4;v.Buffer.Flags=D3D11_BUFFER_UAV_FLAG_RAW;
    return SUCCEEDED(dev->CreateUnorderedAccessView(*out,&v,uav));
}
}
struct Session::State{
    ComPtr<Context> immediate;ComPtr<ID3D11Device> device;ComPtr<ID3D11ComputeShader> validate;
    ComPtr<ID3D11Buffer> wanted,stamp,result,gate,zero;ComPtr<ID3D11UnorderedAccessView> stamp_uav,result_uav;
    std::atomic<bool> retired{};
    uint64_t generation{},issued{},last_tick{},last_frame{};
    void set_request(const Words& w){
        auto* c=immediate.Get();auto update=orig<Update>(c,vt::Context_UpdateSubresource);const auto dst=range(16,sizeof(w));
        update(c,wanted.Get(),0,nullptr,w.data(),0,0);update(c,stamp.Get(),0,&dst,w.data(),0,0);
    }
};
Session::Session(std::unique_ptr<State> st):s(std::move(st)){}
Session::~Session(){retire();}
std::shared_ptr<Session> Session::create(Context* immediate){
    if(!immediate||immediate->GetType()!=D3D11_DEVICE_CONTEXT_IMMEDIATE)return {};
    auto s=std::make_unique<State>();s->immediate=immediate;immediate->GetDevice(&s->device);auto* d=s->device.Get();
    if(FAILED(d->CreateComputeShader(code,sizeof(code),nullptr,&s->validate))||
       !buffer(d,32,D3D11_BIND_CONSTANT_BUFFER,&s->wanted)||!buffer(d,16,D3D11_BIND_CONSTANT_BUFFER,&s->gate)||
       !buffer(d,16,0,&s->zero)||!buffer(d,16,D3D11_BIND_UNORDERED_ACCESS,&s->result,&s->result_uav)||
       !buffer(d,48,D3D11_BIND_UNORDERED_ACCESS,&s->stamp,&s->stamp_uav))return {};
    return std::shared_ptr<Session>(new Session(std::move(s)));
}
ID3D11Buffer* Session::request() const{return s->wanted.Get();}
ID3D11Buffer* Session::lookup_gate() const{return s->gate.Get();}
void Session::invalidate(Context* recording) const{
    if(same_device(recording,s->device.Get()))orig<Copy>(recording,vt::Context_CopyResource)(recording,s->gate.Get(),s->zero.Get());
}
void Session::abort(){
    if(s->retired.load())return;
    s->generation=0;s->set_request({});invalidate(s->immediate.Get());
}
void Session::retire(){
    if(s->retired.exchange(true))return;
    s->generation=0;s->set_request({});invalidate(s->immediate.Get());
}
void Session::close(uint64_t id){if(id&&s->generation==id)abort();}
Exposure Session::expose(uint64_t tick,uint64_t serial,uint32_t lens,bool selected){
    if(s->retired.load())return {};
    abort();
    if(!serial||serial<s->last_frame||tick<s->last_tick||(serial==s->last_frame&&tick!=s->last_tick))return {};
    s->last_frame=serial;s->last_tick=tick;
    if(!selected)return {};
    if(s->issued==UINT64_MAX){retire();return {};}
    const auto id=++s->issued;s->generation=id;
    s->set_request({UINT(id),UINT(id>>32),UINT(tick),UINT(tick>>32),UINT(serial),UINT(serial>>32),lens,1});
    return Exposure(shared_from_this(),id);
}
bool Session::publish(Context* c,uint64_t serial,ID3D11Buffer* evidence,UINT offset) const{
    if(!same_device(c,s->device.Get()))return false;
    // A validation or source failure cannot leave a previously completed page writer open.
    invalidate(c);
    if(s->retired.load()||!serial||(offset&3)||!same_device(evidence,s->device.Get()))return false;
    D3D11_BUFFER_DESC d{};evidence->GetDesc(&d);if(uint64_t(offset)+4>d.ByteWidth||(d.BindFlags&D3D11_BIND_CONSTANT_BUFFER))return false;
    const UINT receipt[2]={UINT(serial),UINT(serial>>32)};const auto recorded=range(0,sizeof(receipt)),count_word=range(offset,4);
    orig<Update>(c,vt::Context_UpdateSubresource)(c,s->stamp.Get(),0,&recorded,receipt,0,0);
    orig<CopyRange>(c,vt::Context_CopySubresourceRegion)(c,s->stamp.Get(),0,8,0,0,evidence,0,&count_word);
    ComPtr<ID3D11ComputeShader> old_cs;std::array<ID3D11ClassInstance*,D3D11_SHADER_MAX_INTERFACES> old_instances{};UINT count=old_instances.size();
    c->CSGetShader(&old_cs,old_instances.data(),&count);ID3D11UnorderedAccessView* old_u[2]{};c->CSGetUnorderedAccessViews(0,2,old_u);
    auto set_cs=orig<SetShader>(c,vt::Context_CSSetShader);auto set_u=orig<SetUavs>(c,vt::Context_CSSetUnorderedAccessViews);
    ID3D11UnorderedAccessView* priv[]={s->result_uav.Get(),s->stamp_uav.Get()};set_cs(c,s->validate.Get(),nullptr,0);set_u(c,0,2,priv,nullptr);
    orig<Dispatch>(c,vt::Context_Dispatch)(c,1,1,1);
    set_u(c,0,2,old_u,nullptr);set_cs(c,old_cs.Get(),old_instances.data(),count);
    for(auto* p:old_u)if(p)p->Release();
    for(auto* p:old_instances)if(p)p->Release();
    orig<Copy>(c,vt::Context_CopyResource)(c,s->gate.Get(),s->result.Get());return true;
}
Exposure::Exposure(std::shared_ptr<Session> s,uint64_t id):session(std::move(s)),generation(id){}
Exposure::Exposure(Exposure&& other)noexcept:session(std::move(other.session)),generation(std::exchange(other.generation,0)){}
Exposure& Exposure::operator=(Exposure&& other)noexcept{
    if(this!=&other){close();session=std::move(other.session);generation=std::exchange(other.generation,0);}return *this;
}
void Exposure::close(){if(session)session->close(generation);generation=0;session.reset();}
Exposure::~Exposure(){close();}
}
