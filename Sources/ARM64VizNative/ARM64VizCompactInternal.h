/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARM64VIZ_COMPACT_INTERNAL_H
#define ARM64VIZ_COMPACT_INTERNAL_H
#include "ARM64VizCompact.h"
#include <stddef.h>
#include <limits.h>
typedef struct {uint8_t opcode,aux,shift,condition;uint32_t dst,a,b;int32_t immediate;} AVZNativeCompactOp;
_Static_assert(sizeof(AVZNativeCompactOp)==20,"compact op size");
enum {C_COLD,C_I32=1,C_I64=5,C_R32=9,C_R64=13,C_B=17,C_BCOND,C_CBZ32,C_CBZ64,C_TBZ,C_BR,C_UDIV32,C_UDIV64,C_SDIV32,C_SDIV64,C_ADC32,C_ADC64,C_LD32,C_LD64,C_ST32,C_ST64,C_LOG32,C_LOG64,C_CCMP32,C_CCMP64,C_CCMPI32,C_CCMPI64,C_CSEL32,C_CSEL64,C_ADR,C_ADRP,C_MOV32,C_MOV64,C_NOP,C_PAIR32,C_PAIR64,C_REGOFF32,C_REGOFF64,C_LD8,C_LD16,C_ST8,C_ST16,C_REGOFF8,C_REGOFF16,C_LOGI32,C_LOGI64,C_BFM32,C_BFM64,C_VLOG,C_END};
uint32_t avz_native_compact_zero_offset(void);
uint32_t avz_native_compact_discard_offset(void);
static inline uint32_t compact_read(unsigned n,int sp){return n<31?(uint32_t)(offsetof(AVZNativeCPU,x)+n*8):(uint32_t)(sp?offsetof(AVZNativeCPU,sp):avz_native_compact_zero_offset());}
static inline uint32_t compact_write(unsigned n,int sp){return n<31?(uint32_t)(offsetof(AVZNativeCPU,x)+n*8):(uint32_t)(sp?offsetof(AVZNativeCPU,sp):avz_native_compact_discard_offset());}
static inline AVZNativeCompactOp compact_prepare(const AVZNativeInstruction*i){
 AVZNativeCompactOp o={.aux=i->flags,.shift=i->shift_amount,.condition=i->condition,.dst=compact_write(i->rd,0),.a=compact_read(i->rn,0),.b=compact_read(i->rm,0),.immediate=(int32_t)i->immediate};
 const int wide=i->bits==64;if(i->immediate<INT32_MIN||i->immediate>INT32_MAX)o.immediate=0;
 switch(i->kind){
 case AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE:if((i->bits==32||wide)&&i->flags<4){o.opcode=(wide?C_I64:C_I32)+i->flags;o.a=compact_read(i->rn,1);o.dst=compact_write(i->rd,!(i->flags&2));}break;
 case AVZ_NATIVE_OP_ADD_SUB_SHIFTED_REGISTER:if((i->bits==32||wide)&&i->flags<4&&i->shift_type==0)o.opcode=(wide?C_R64:C_R32)+i->flags;break;
 case AVZ_NATIVE_OP_ADD_SUB_CARRY:if(i->bits==32||wide)o.opcode=wide?C_ADC64:C_ADC32;break;
 case AVZ_NATIVE_OP_BRANCH:o.opcode=C_B;break;
 case AVZ_NATIVE_OP_BCOND:o.opcode=C_BCOND;break;
 case AVZ_NATIVE_OP_CBZ:o.opcode=wide?C_CBZ64:C_CBZ32;o.a=compact_read(i->rt,0);break;
 case AVZ_NATIVE_OP_TBZ:o.opcode=C_TBZ;o.a=compact_read(i->rt,0);break;
 case AVZ_NATIVE_OP_REGISTER_BRANCH:o.opcode=C_BR;break;
 case AVZ_NATIVE_OP_DATA_PROCESSING_TWO_SOURCE:if((i->bits==32||wide)&&i->flags==2)o.opcode=wide?C_UDIV64:C_UDIV32;else if((i->bits==32||wide)&&i->flags==3)o.opcode=wide?C_SDIV64:C_SDIV32;break;
 case AVZ_NATIVE_OP_LOAD_STORE_SIGNED_IMMEDIATE:
 case AVZ_NATIVE_OP_LOAD_STORE_UNSIGNED_IMMEDIATE:
  if(i->flags>1)break;
  switch(i->width){
   case 1:o.opcode=i->flags?C_LD8:C_ST8;break;
   case 2:o.opcode=i->flags?C_LD16:C_ST16;break;
   case 4:o.opcode=i->flags?C_LD32:C_ST32;break;
   case 8:o.opcode=i->flags?C_LD64:C_ST64;break;
   default:break;
  }
  if(o.opcode!=C_COLD){o.a=compact_read(i->rn,1);o.b=compact_read(i->rt,0);o.dst=compact_write(i->rt,0);}
  break;
 case AVZ_NATIVE_OP_LOAD_STORE_PAIR:if((i->width==4||i->width==8)&&!(i->flags&~11u)){
  const int load=i->flags&1;const unsigned post=((i->raw>>23)&3)==1;
  o.opcode=i->width==8?C_PAIR64:C_PAIR32;o.a=compact_read(i->rn,1);
  o.dst=load?compact_write(i->rt,0):compact_read(i->rt,0);
  o.b=load?compact_write(i->rd,0):compact_read(i->rd,0);
  o.immediate=(int32_t)((i->flags&8)?i->immediate2:i->immediate);
  o.aux=i->flags|(post?16:0);o.shift=i->width;
 }break;
 case AVZ_NATIVE_OP_LOAD_STORE_REGISTER_OFFSET:
  if(i->flags>1)break;
  switch(i->width){
   case 1:o.opcode=C_REGOFF8;break;
   case 2:o.opcode=C_REGOFF16;break;
   case 4:o.opcode=C_REGOFF32;break;
   case 8:o.opcode=C_REGOFF64;break;
   default:break;
  }
  if(o.opcode!=C_COLD){
   o.a=compact_read(i->rn,1);o.b=compact_read(i->rm,0);
   o.dst=i->flags?compact_write(i->rt,0):compact_read(i->rt,0);
  }
  break;
 case AVZ_NATIVE_OP_BITFIELD_MOVE:if((i->bits==32||wide)&&i->flags<3&&i->shift_amount<i->bits&&i->condition<i->bits){o.opcode=wide?C_BFM64:C_BFM32;o.a=compact_read(i->rn,0);o.b=compact_read(i->rd,0);o.dst=compact_write(i->rd,0);o.shift=i->shift_amount;o.condition=i->condition;}break;
 case AVZ_NATIVE_OP_LOGICAL_IMMEDIATE:if((i->bits==32||wide)&&i->flags<4){o.opcode=wide?C_LOGI64:C_LOGI32;o.a=compact_read(i->rn,0);o.dst=compact_write(i->rd,i->flags!=3);o.immediate=(int32_t)(uint32_t)i->immediate;o.b=(uint32_t)((uint64_t)i->immediate>>32);}break;
 case AVZ_NATIVE_OP_LOGICAL_SHIFTED_REGISTER:if(i->bits==32||wide){o.opcode=wide?C_LOG64:C_LOG32;o.condition=i->shift_type;}break;
 case AVZ_NATIVE_OP_CONDITIONAL_COMPARE_REGISTER:if(i->bits==32||wide){o.opcode=wide?C_CCMP64:C_CCMP32;o.condition=(i->condition&15)|((i->raw&15)<<4);}break;
 case AVZ_NATIVE_OP_CONDITIONAL_COMPARE_IMMEDIATE:if(i->bits==32||wide){o.opcode=wide?C_CCMPI64:C_CCMPI32;o.condition=(i->condition&15)|((i->raw&15)<<4);}break;
 case AVZ_NATIVE_OP_CONDITIONAL_SELECT:if(i->bits==32||wide)o.opcode=wide?C_CSEL64:C_CSEL32;break;
 case AVZ_NATIVE_OP_ADR:if(i->immediate>=INT32_MIN&&i->immediate<=INT32_MAX)o.opcode=(i->flags&1)?C_ADRP:C_ADR;break;
 case AVZ_NATIVE_OP_MOVE_WIDE:if(i->bits==32||wide){o.opcode=wide?C_MOV64:C_MOV32;o.a=compact_read(i->rd,0);o.immediate=(i->raw>>5)&65535;}break;
 case AVZ_NATIVE_OP_SIMD_ORR_VECTOR:
  if(i->flags<=15&&i->rd<32&&i->rn<32&&i->rm<32){
   o.opcode=C_VLOG;
   o.dst=(uint32_t)(offsetof(AVZNativeCPU,v)+i->rd*sizeof(AVZNativeVectorRegister));
   o.a=(uint32_t)(offsetof(AVZNativeCPU,v)+i->rn*sizeof(AVZNativeVectorRegister));
   o.b=(uint32_t)(offsetof(AVZNativeCPU,v)+i->rm*sizeof(AVZNativeVectorRegister));
  }
  break;
 case AVZ_NATIVE_OP_NOP:o.opcode=C_NOP;break;
 default:break;
 }
 return o;
}
const AVZNativeCompactOp *avz_native_decoded_block_compact_ops(AVZNativeBlockCache *,const AVZNativeDecodedBlock *);
#endif
