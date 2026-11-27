#include "frame.h"
#include "camera_input.h"
#include "gather.h"
#include "keys.h"
#include "rig/local_lights.h"
#include <charconv>
#include <cstring>
#include <system_error>
#include <wrl/client.h>

namespace aco::rig::optical_gi {
bool read_selection(FILE* file,unsigned views,Selection& selection) {
  if (!file || !views) return false;
  char marker[32]{}, option[16]{}, value[20]{}, extra{};
  int n=fscanf(file,"%31s %15s %19s %c",marker,option,value,&extra);
  if (strcmp(marker,"PHAROS_OPTICAL_GI_1") || (n!=1 && n!=3)) return false;
  Selection result{};
  result.enabled=true;
  if (n==3) {
    if (strcmp(option,"views")) return false;
    unsigned index=0;
    const char* end=value+strlen(value);
    const auto parsed=std::from_chars(value,end,index);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end || index>=views) return false;
    result.only=index;
  }
  selection=result;
  return true;
}
bool open(ID3D11DeviceContext* context,unsigned selected_views) {
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  context->GetDevice(&device);
  if (gi_pages::open(context) && gi_gather::open(device.Get(),selected_views)) return true;
  stop();
  return false;
}
void stop() {
  gi_pages::stop();
  gi_gather::stop();
}
Frame::Frame(ID3D11DeviceContext* ctx,uint64_t tick,uint64_t serial,bool enabled)
    :context_(ctx),tick_(tick),serial_(serial),active_(enabled && serial!=0) {
  if (!active_) return;
  std::vector<gi_gather::Page> keys;
  if (gi_gather::poll(ctx,keys)) gather_keys(std::span<const gi_gather::Page>(keys),plan_);
  // Every exposure starts with its own request. A delayed readback supplies no current plan.
  gathering_=gi_gather::start(ctx);
}
Frame::~Frame() {
  finish_lens();
  if (gathering_) gi_gather::off(context_);
}
void Frame::select(unsigned lens,const View& view,bool selected) {
  if (!active_) return;
  finish_lens();
  bool source_ready=false;
  if (selected) {
    LightingCamera source{};
    const bool current=local_lights::game_camera(source) && set_cameras(plan_,source,view);
    if (gathering_) {
      if (current && gi_gather::lens(context_,scheduled_++,source,view)) lens_open_=true;
      else {gi_gather::off(context_);gathering_=false;}
    }
    source_ready=current && plan_.rows[0][0] && gi_pages::set_plan(context_,plan_);
  }
  exposure_=gi_pages::expose(tick_,serial_,lens,source_ready);
}
void Frame::finish_lens() {
  exposure_.close();
  if (lens_open_) gi_gather::off(context_);
  lens_open_=false;
}
void Frame::finish() {
  if (!active_) return;
  finish_lens();
  if (gathering_) gi_gather::submit(context_);
  gathering_=false;
  active_=false;
}
}
