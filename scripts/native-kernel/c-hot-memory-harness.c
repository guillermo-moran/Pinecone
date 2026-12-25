/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _DARWIN_C_SOURCE
#include "ARM64VizHotMemory.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
static unsigned callbacks,cases;
static uint8_t *fill(void *p,uint64_t a,uint8_t w,uint8_t write){(void)p;(void)a;(void)w;(void)write;callbacks++;return NULL;}
static int read_slow(void*p,uint64_t a,uint8_t w,uint64_t*v){(void)p;(void)a;(void)w;(void)v;callbacks++;return 0;}
static int write_slow(void*p,uint64_t a,uint8_t w,uint64_t v){(void)p;(void)a;(void)w;(void)v;callbacks++;return 0;}
static void prime(AVZNativeSparseRAM *ram,uint64_t address,uint8_t *host){
 const uint64_t page=address>>12;
 const AVZNativeSparseRAMLane lane={avz_native_sparse_ram_tag(ram,address),host};
 ram->pages[(page^(page>>8))&(AVZ_NATIVE_SPARSE_RAM_SLOTS-1)]=(AVZNativeSparseRAMPage){lane,lane};
}
static void miss(AVZNativeSparseRAM *ram,uint64_t address,uint8_t width,uint8_t *bytes){
 uint8_t before[4096];memcpy(before,bytes,4096);uint64_t a=0x1111,b=0x2222;
 assert(!avz_native_sparse_ram_read_pair_hit(ram,address,width,&a,&b));assert(a==0x1111&&b==0x2222);
 assert(!avz_native_sparse_ram_write_pair_hit(ram,address,width,3,4));assert(!memcmp(before,bytes,4096));assert(!callbacks);cases++;
}
int main(void){
 long host_page=sysconf(_SC_PAGESIZE);assert(host_page>=4096);size_t length=(size_t)host_page*2;
 uint8_t *mapping=mmap(NULL,length,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);assert(mapping!=MAP_FAILED);assert(!mprotect(mapping+host_page,(size_t)host_page,PROT_NONE));
 uint8_t *bytes=mapping+host_page-4096;memset(bytes,0,4096);
 AVZNativeSparseRAM ram={.fill=fill,.slow_read=read_slow,.slow_write=write_slow,.epoch=7,.enabled=1};const uint64_t base=0x8000;prime(&ram,base,bytes);
 for(unsigned width=4;width<=8;width+=4)for(unsigned offset=0;offset+2*width<=4096;offset+=width){
  uint64_t first=UINT64_C(0x11223344deadbeef)^offset,second=UINT64_C(0xaabbccdd80000000)^offset,a=0,b=0;
  assert(avz_native_sparse_ram_write_pair_hit(&ram,base+offset,width,first,second));assert(avz_native_sparse_ram_read_pair_hit(&ram,base+offset,width,&a,&b));
  uint64_t mask=width==4?UINT32_MAX:UINT64_MAX;assert(a==(first&mask)&&b==(second&mask));cases++;
 }
 miss(&ram,base+4092,4,bytes);miss(&ram,base+4088,8,bytes);miss(&ram,base+1,4,bytes);miss(&ram,base+4,8,bytes);miss(&ram,base,1,bytes);miss(&ram,base,16,bytes);
 ram.enabled=0;miss(&ram,base,8,bytes);ram.enabled=1;ram.epoch++;miss(&ram,base,8,bytes);prime(&ram,base,bytes);
 miss(&ram,base+4096,8,bytes);miss(&ram,UINT64_C(0xab00000000008000),8,bytes);ram.tbi=1;
 assert(avz_native_sparse_ram_write_pair_hit(&ram,UINT64_C(0xab00000000008000),8,5,6));uint64_t a,b;assert(avz_native_sparse_ram_read_pair_hit(&ram,base,8,&a,&b)&&a==5&&b==6);cases++;
 uint64_t page=base>>12;AVZNativeSparseRAMPage *entry=&ram.pages[(page^(page>>8))&(AVZ_NATIVE_SPARSE_RAM_SLOTS-1)];entry->write.tag=0;
 assert(!avz_native_sparse_ram_write_pair_hit(&ram,base,8,7,8));assert(avz_native_sparse_ram_read_pair_hit(&ram,base,8,&a,&b)&&a==5&&b==6);entry->read.tag=0;
 a=9;b=10;assert(!avz_native_sparse_ram_read_pair_hit(&ram,base,8,&a,&b)&&a==9&&b==10);cases++;
 // A wrapped lease must not revive an older tag. Keep the full untagged
 // virtual address in a separate test of the longest representable page tag.
 ram.tbi=0;ram.epoch=1;prime(&ram,base,bytes);
 ram.epoch=AVZ_NATIVE_SPARSE_RAM_EPOCHS-1;
 const uint64_t high=UINT64_MAX-4095;
 prime(&ram,high,bytes);
 assert(avz_native_sparse_ram_read_pair_hit(&ram,high,8,&a,&b)&&a==5&&b==6);
 miss(&ram,base,8,bytes);
 avz_native_sparse_ram_begin(&ram,0);
 assert(ram.epoch==1);
 miss(&ram,base,8,bytes);miss(&ram,high,8,bytes);
 assert(!callbacks);assert(!munmap(mapping,length));
 uint64_t random=UINT64_C(0x123456789abcdef0);const unsigned shifts[]={0,1,2,3,31,32,63};
 for(unsigned n=0;n<1024;n++){random^=random<<13;random^=random>>7;random^=random<<17;
  for(unsigned option=0;option<8;option++)for(unsigned j=0;j<sizeof(shifts)/sizeof(shifts[0]);j++){
   uint64_t out=0x7777;int ok=avz_native_hot_register_offset(random,(uint8_t)option,(uint8_t)shifts[j],&out);
   if(option==2||option==3||option==6||option==7){uint64_t expected=option==2?(uint32_t)random:option==6?(uint64_t)(int64_t)(int32_t)(uint32_t)random:random;assert(ok&&out==(expected<<shifts[j]));}
   else assert(!ok&&out==0x7777);cases++;
  }
 }
 uint64_t out=0x7777;assert(!avz_native_hot_register_offset(1,3,64,&out)&&out==0x7777);assert(!avz_native_hot_register_offset(1,3,0,NULL));
 printf("PASS native hit-only pair/offset helpers cases=%u (guard-page boundary, tags, permissions, epoch, poisoned outputs, no callbacks)\n",cases);return 0;
}
