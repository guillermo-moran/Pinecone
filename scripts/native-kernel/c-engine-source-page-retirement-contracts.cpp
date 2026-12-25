/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Bounded actual-native proof: colliding two-page sources and alias guards. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
namespace {
constexpr uint64_t a=0x8998000,b=0x8999000,u=0x88f7000,alias=0xa100000,publisher=0xa200000;
void words(FILE*f,size_t offset,std::initializer_list<uint32_t> value){check(pwrite(fileno(f),value.begin(),value.size()*4,offset)==ssize_t(value.size()*4),"source bytes");}
void execute(Fixture&f,uint64_t start,unsigned budget,uint64_t value,unsigned count){
 arm64::CpuState c;c.pc=start;c.sp=data+page;c.nzcv=0xa0000000;c.tls=123;for(unsigned v=0;v<32;v++)for(unsigned k=0;k<16;k++)c.vectors[v].bytes[k]=std::byte(v+k);
 auto before=c;unsigned retired=0;bool done=false;
 for(unsigned n=0;n<16&&!done;n++){auto r=f.run(c,budget);retired+=r.retired_instructions;check(retired<=count,"no duplicate prefix");check(r.reason==ExitReason::instruction_budget||r.reason==ExitReason::system_call,"precise source restart category");done=r.reason==ExitReason::system_call;
  if(start==a+4092){const uint64_t pcs[]={a+4092,b,b+256,b+260,b+264};check(c.pc==pcs[retired],"noncontiguous cross-page exact PC");check(c.registers[0]==(retired==0?0:retired<3?1:value),"cross-page exact committed register prefix");}
 }
 check(done&&retired==count&&c.registers[0]==value,"fresh alias/source bytes and exact retirement");for(unsigned g=1;g<31;g++)check(c.registers[g]==0,"unrelated GPR");check(c.sp==before.sp&&c.nzcv==before.nzcv&&c.tls==before.tls&&c.fpcr==before.fpcr&&c.fpsr==before.fpsr&&!memcmp(c.vectors.data(),before.vectors.data(),sizeof c.vectors),"full SP/NZCV/TLS/FP/SIMD preserved");
}
void test(unsigned budget){Fixture f(false);FILE*source=tmpfile(),*replacement=tmpfile();check(source&&replacement&&!ftruncate(fileno(source),3*page)&&!ftruncate(fileno(replacement),page),"backing");
 words(source,4092,{0x91000400});words(source,page,{0x14000040});words(source,page+256,{0x91000400,0xd4000001});words(source,2*page,{0x91001c00,0xd4000001});words(replacement,0,{0x14000040});words(replacement,256,{0x91003400,0xd4000001});
 for(auto m:{std::pair{a,0ULL},std::pair{b,page},std::pair{u,2*page},std::pair{alias,page}})check(!darwin_uml_static_vm_map_generation(1,(void*)m.first,fileno(source),m.second,page,PROT_READ|PROT_EXEC,1,0),"native source map");
 check(!darwin_uml_static_vm_map_generation(2,(void*)publisher,fileno(source),page,page,PROT_READ|PROT_EXEC,1,0),"shared publisher");
 // Older target entry, cross-page block, colliding unrelated bucket,
 // and a separate virtual alias all become warm before publication.
 execute(f,b+256,budget,1,2);for(unsigned n=0;n<4;n++)execute(f,a+4092,budget,2,4);execute(f,u,budget,7,2);execute(f,alias+256,budget,1,2);auto initial=pinecone::c_engine_cache_snapshot(*f.engine);
 words(source,page+256,{0x91002400,0xd4000001});check(!darwin_uml_static_vm_invalidate_code_generation(2,publisher,page),"other generation physical publication");
 execute(f,a+4092,budget,10,4);auto changed=pinecone::c_engine_cache_snapshot(*f.engine);check(changed.reset_epoch==initial.reset_epoch,"definite publication retains unrelated cached pages");
 execute(f,u,budget,7,2);auto unrelated=pinecone::c_engine_cache_snapshot(*f.engine);check(unrelated.decodes==changed.decodes&&unrelated.hits>changed.hits,"unrelated colliding page retained");
 execute(f,alias+256,budget,9,2);auto observed_alias=pinecone::c_engine_cache_snapshot(*f.engine);check(observed_alias.reset_epoch==initial.reset_epoch&&observed_alias.decodes>unrelated.decodes,"otherVA alias independently refetched with fresh code");
 // Replacing a mapped source invalidates dependent blocks. Its old-backing
 // alias must still see the old bytes, even if its version also advances.
 check(!darwin_uml_static_vm_map_generation(1,(void*)b,fileno(replacement),0,page,PROT_READ|PROT_EXEC,1,0),"replace source identity");execute(f,a+4092,budget,14,4);
 auto remapped=pinecone::c_engine_cache_snapshot(*f.engine);check(remapped.reset_epoch==observed_alias.reset_epoch,"remap retains unrelated cached pages");
 execute(f,u,budget,7,2);
 auto retained=pinecone::c_engine_cache_snapshot(*f.engine);check(retained.decodes==remapped.decodes,"remap preserves unaffected decoded code");
 execute(f,alias+256,budget,9,2);
 check(!darwin_uml_static_vm_destroy(2),"publisher destroy");fclose(source);fclose(replacement);printf("PASS native colliding sources/alias/remap budget=%u\n",budget);
}

void remap_burst() {
 Fixture f(false);
 constexpr uint64_t start=0x9400000;
 constexpr unsigned count=10;
 FILE *old=tmpfile(), *replacement=tmpfile();
 check(old&&replacement&&!ftruncate(fileno(old),count*page)&&
       !ftruncate(fileno(replacement),count*page),"remap burst backing");
 for(unsigned n=0;n<count;n++){
  words(old,n*page,{0x91000400,0xd4000001});
  words(replacement,n*page,{0x91001c00,0xd4000001});
 }
 check(!darwin_uml_static_vm_map_generation(1,(void*)start,fileno(old),0,
       count*page,PROT_READ|PROT_EXEC,1,0),"map original executable range");
 for(unsigned n=0;n<count;n++)execute(f,start+n*page,64,1,2);
 const auto initial=pinecone::c_engine_cache_snapshot(*f.engine);
 check(!darwin_uml_static_vm_map_generation(1,(void*)start,fileno(replacement),0,
       count*page,PROT_READ|PROT_EXEC,1,0),"replace executable range");
 execute(f,start,64,7,2);
 check(pinecone::c_engine_cache_snapshot(*f.engine).reset_epoch==initial.reset_epoch,
       "isolated remap still uses selective retirement");
 for(unsigned n=1;n<count;n++)execute(f,start+n*page,64,7,2);
 check(pinecone::c_engine_cache_snapshot(*f.engine).reset_epoch==initial.reset_epoch+1,
       "remap burst produces one generation-local clear");
 fclose(old);fclose(replacement);
}
}
int main(){uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};for(unsigned n:{1,2,3,64})test(n);remap_burst();return 0;}
