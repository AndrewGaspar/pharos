#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace aco::rig::optical_gi {
constexpr unsigned max_pages = 256;
constexpr unsigned table_size = 512;
constexpr unsigned max_probes = 16;
constexpr unsigned atlas_signature = 0x47494c32u;

inline uint32_t home_slot(const uint32_t (&row)[4]) {
  uint32_t hash = (2166136261u ^ row[3]) * 16777619u;
  for (unsigned k=0;k<3;++k) hash = (hash ^ row[k]) * 16777619u;
  return hash & (table_size-1);
}

// A key may displace a nearer occupant. Record changed slots until it finds space
// so an overcrowded group cannot evict a higher-priority, already admitted key.
template<class Input>
bool insert_key(Input& input, unsigned page, bool& duplicate) {
  auto slot = [&](unsigned i) -> uint32_t& { return input.rows[297+i/4][i%4]; };
  const auto& row = input.rows[41+page];
  unsigned probe=0, index=home_slot(row), moving=page;
  struct Change { unsigned index, prior; };
  std::array<Change,table_size> changes;
  unsigned changed=0;
  for (unsigned visited=0;visited<table_size && probe<max_probes;++visited) {
    auto& current=slot(index);
    if (!current) { current=moving+1;return true; }
    unsigned resident=current-1;
    const auto& stored=input.rows[41+resident];
    const auto& key=input.rows[41+moving];
    if (key[0]==stored[0] && key[1]==stored[1] && key[2]==stored[2] && key[3]==stored[3]) {
      duplicate=true;break;
    }
    unsigned distance=(index-home_slot(stored)) & (table_size-1);
    if (distance<probe) {
      changes[changed++]={index,current};
      current=moving+1;moving=resident;probe=distance;
    }
    index=(index+1)&(table_size-1);
    ++probe;
  }
  while (changed) {
    const auto& c=changes[--changed];slot(c.index)=c.prior;
  }
  return false;
}

template<class Input,class Page>
bool gather_keys(std::span<const Page> pages,Input& output) {
  output={};
  if (pages.size()>max_pages) return false;
  Input next{};
  unsigned count=0;
  for (const auto& page:pages) {
    if (page.level>4) return false;  // Origins' verified native five-level layout.
    auto& row=next.rows[41+count];
    for (unsigned j=0;j<3;++j) {
      const auto coordinate=page.key[j];
      if (coordinate < -1000000 || coordinate > 1000000) return false;
      row[j]=static_cast<uint32_t>(coordinate);
    }
    row[3]=page.level;
    bool duplicate=false;
    if (insert_key(next,count,duplicate)) ++count;
    else if (duplicate) return false;
    else for (auto& word:row) word=0;
  }
  if (count) {
    next.rows[0][0]=count;next.rows[0][1]=table_size-1;next.rows[0][3]=5;
    auto& plane=next.rows[425];
    plane[0]=16;plane[1]=8;plane[2]=1280;plane[3]=atlas_signature;
  }
  output=next;
  return true;
}
}
