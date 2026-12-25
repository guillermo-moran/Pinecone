/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "c-engine-generation-policy.hpp"
#include <vector>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
static void check(bool ok){if(!ok)abort();}
int main(){using pinecone::detail::GenerationReuseProfile;for(unsigned roots:{1,16,24,32,64,128,129}){GenerationReuseProfile s;std::array<std::vector<unsigned long>,4> refs;std::array<uint64_t,4> misses{};constexpr unsigned caps[]={16,24,32,64};for(unsigned n=0;n<10000;n++){unsigned long id=((n*4051u)%roots)*4096UL+17;bool replace=n%977==0;s.access(id,replace);for(unsigned c=0;c<4;c++){auto &v=refs[c];auto i=std::find(v.begin(),v.end(),id);if(replace&&i!=v.end()){v.erase(i);i=v.end();}if(i==v.end())misses[c]++;else v.erase(i);v.insert(v.begin(),id);if(v.size()>caps[c])v.pop_back();check(s.misses[c]==misses[c]);}check(s.count<=128&&s.events==n+1);}check(s.lifetime_resets==11);}
 GenerationReuseProfile same;for(unsigned n=0;n<10000;n++)same.access(0);for(auto m:same.misses)check(m==1);puts("PASS shadowLRU128 vs4 independent exact reference LRUs; full ids,zero,retirement reset,129-root overflow,stable fastpath");return 0;}
