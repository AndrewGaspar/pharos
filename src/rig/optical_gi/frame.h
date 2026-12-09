#pragma once
#include "pages.h"
#include <cstdio>
#include <optional>

namespace aco::rig {
struct View;
namespace optical_gi {
struct Selection {
  bool enabled=false;
  std::optional<unsigned> only;
  bool includes(unsigned index) const { return enabled && (!only || *only==index); }
};
bool read_selection(FILE*,unsigned views,Selection&);
bool open(ID3D11DeviceContext*,unsigned selected_views);
void stop();

class Frame {
public:
  Frame(ID3D11DeviceContext*,uint64_t tick,uint64_t recorder_serial,bool enabled);
  ~Frame();
  void select(unsigned lens,const View&,bool selected);
  void finish_lens();
  void finish();
  Frame(const Frame&)=delete;
  Frame& operator=(const Frame&)=delete;
private:
  ID3D11DeviceContext* context_;
  uint64_t tick_,serial_;
  unsigned scheduled_=0;
  bool active_=false,gathering_=false,lens_open_=false;
  gi_pages::Input plan_{};
  gi_freshness::Exposure exposure_;
};
}
}
