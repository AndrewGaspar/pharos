#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

namespace aco::gi_pages::adaptive {
constexpr unsigned page_budget=256;
using Key=std::array<int32_t,3>;
struct Entry {uint32_t token,votes;};
struct LevelHistogram {
    Key anchor;
    unsigned samples{},errors{};
    std::span<const Entry> table;
};
struct Page {unsigned level;Key key;};
struct LevelPlan {bool complete=false;std::vector<Page> pages;};

inline Key decode(uint32_t token,const Key& origin) {
    uint32_t bits=token-1;
    return {origin[0]+int(bits&4095)-2048,origin[1]+int((bits>>12)&4095)-2048,
            origin[2]+int(bits>>24)-128};
}

// First cover every occupied native level, then the largest projected receivers.
// Prioritize the immediate, demanded face neighbours of those levels' two most
// visible pages before spending the remaining budget on projected surface area.
inline LevelPlan select_levels(std::span<const LevelHistogram> levels,unsigned budget) {
    if(levels.empty()||levels.size()>8||!budget||budget>page_budget)return {};
    struct Candidate {Page page;unsigned votes;bool chosen=false;};
    std::vector<Candidate> ranked;
    unsigned occupied=0;
    for(unsigned i=0;i<levels.size();++i){
        const auto& bank=levels[i];
        if(bank.errors||bank.table.size()!=32768||
           std::any_of(bank.anchor.begin(),bank.anchor.end(),[](int v){return v < -1000000||v>1000000;}))return {};
        uint64_t total=0;
        for(const Entry& e:bank.table){
            if(!e.token&&!e.votes)continue;
            if(!e.token||!e.votes)return {};
            ranked.push_back({{i,decode(e.token,bank.anchor)},e.votes});
            total+=e.votes;
        }
        if(total!=uint64_t(bank.samples)*8)return {};
        occupied+=total!=0;
    }
    std::sort(ranked.begin(),ranked.end(),[](const Candidate& x,const Candidate& y){
        if(x.votes!=y.votes)return x.votes>y.votes;
        if(x.page.level!=y.page.level)return x.page.level<y.page.level;
        return x.page.key<y.page.key;
    });
    LevelPlan plan;
    plan.pages.reserve(std::min<size_t>(budget,ranked.size()));
    std::array<unsigned,8> counts{};
    std::array<std::array<Key,2>,8> leaders{};
    auto add=[&](Candidate& candidate){
        const auto& page=candidate.page;
        const unsigned count=counts[page.level]++;
        if(count<2)leaders[page.level][count]=page.key;
        candidate.chosen=true;
        plan.pages.push_back(page);
    };
    const unsigned prefix=std::min(budget,128u);
    const unsigned per_level=occupied?prefix/(2*occupied):0;
    for(auto& candidate:ranked)
        if(counts[candidate.page.level]<per_level)add(candidate);
    for(auto& candidate:ranked){
        if(plan.pages.size()>=prefix)break;
        if(!candidate.chosen)add(candidate);
    }
    const auto initial=counts;
    for(auto& candidate:ranked){
        if(plan.pages.size()>=budget)break;
        if(candidate.chosen)continue;
        const auto& page=candidate.page;
        for(unsigned i=0;i<std::min(initial[page.level],2u);++i){
            const auto& point=leaders[page.level][i];
            int separation=0;
            for(unsigned d=0;d<3;++d)separation+=std::abs(page.key[d]-point[d]);
            if(separation==1){add(candidate);break;}
        }
    }
    for(auto& candidate:ranked){
        if(plan.pages.size()>=budget)break;
        if(!candidate.chosen)add(candidate);
    }
    plan.complete=true;
    return plan;
}
}
