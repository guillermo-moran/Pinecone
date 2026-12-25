/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Bounded admission to the callback-free fixed-register lease. No JIT. */
#if defined(__aarch64__) && defined(__APPLE__)
_Static_assert(C_I32==1&&C_I64==5&&C_B==17&&C_BCOND==18&&C_CBZ32==19&&C_CBZ64==20&&sizeof(AVZNativeCompactOp)==20&&offsetof(AVZNativeCompactOp,immediate)==16,"fixed instruction ABI");
_Static_assert(AVZ_NATIVE_SPARSE_RAM_SLOTS==256&&
               offsetof(AVZNativeSparseRAM,epoch)==32&&
               offsetof(AVZNativeSparseRAM,tbi)==40&&
               offsetof(AVZNativeSparseRAM,enabled)==41&&
               offsetof(AVZNativeSparseRAM,pages)==48&&
               sizeof(AVZNativeSparseRAMPage)==32&&
               offsetof(AVZNativeSparseRAMLane,tag)==0&&
               offsetof(AVZNativeSparseRAMLane,base)==8&&
               offsetof(AVZNativeSparseRAMPage,read)==0&&
               offsetof(AVZNativeSparseRAMPage,write)==16,"fixed sparse RAM ABI");
enum { AVZ_FIXED_MEMORY = 61, AVZ_FIXED_IMM_LOAD = 62, AVZ_FIXED_IMM_STORE = 66 };
/* The compact sentinel is never copied into a fixed execution record. */
_Static_assert(C_END<=AVZ_FIXED_MEMORY,"fixed memory opcode");
_Static_assert(sizeof(AVZFixedOp)==32&&offsetof(AVZFixedOp,op)==8,"fixed threaded record ABI");
extern const int32_t avz_fixed_dispatch_offsets[AVZ_FIXED_IMM_STORE+4];
static int avz_fixed_register_offset(uint32_t offset,int write){
 const uint32_t first=(uint32_t)offsetof(AVZNativeCPU,x);
 if(offset>=first&&offset-first<31*8&&!(offset&7))return 1;
 return offset==(uint32_t)offsetof(AVZNativeCPU,sp)||offset==(write?avz_native_compact_discard_offset():avz_native_compact_zero_offset());
}

/* Normalize widths and index extensions once, before entering the leaf.
 * The leaf consumes these private copies, leaving retained C operands intact. */
static int avz_fixed_memory_op(const AVZNativeCompactOp *op, AVZNativeCompactOp *out) {
 unsigned size;
 switch(op->opcode){
  case C_LD8: case C_ST8: case C_REGOFF8: size=0;break;
  case C_LD16:case C_ST16:case C_REGOFF16:size=1;break;
  case C_LD32:case C_ST32:case C_REGOFF32:size=2;break;
  case C_LD64:case C_ST64:case C_REGOFF64:size=3;break;
  default:return 0;
 }
 const int indexed=op->opcode==C_REGOFF8||op->opcode==C_REGOFF16||
                   op->opcode==C_REGOFF32||op->opcode==C_REGOFF64;
 const unsigned load=op->aux&1;
 const unsigned rt=!indexed&&!load?op->b:op->dst;
 const unsigned extend=indexed?op->condition:0;
 if(!avz_fixed_register_offset(op->a,0)||!avz_fixed_register_offset(rt,load))return 0;
 if(indexed&&(!avz_fixed_register_offset(op->b,0)||op->shift>3||
    (extend!=2&&extend!=3&&extend!=6&&extend!=7)))return 0;
 if(out){
  *out=*op;
  out->opcode=indexed?AVZ_FIXED_MEMORY:(load?AVZ_FIXED_IMM_LOAD:AVZ_FIXED_IMM_STORE)+size;
  out->dst=rt;
  out->condition=size;
  out->aux=load|(extend<<1);
 }
 return 1;
}
static __attribute__((noinline)) int avz_fixed_stream_eligible(AVZNativeHotStream *s){
 if(s->fixed_eligibility)return s->fixed_eligibility==1;
 int good=s->count&&s->count<=16;
 for(size_t i=0;good&&i<s->count;i++){
  const AVZNativeCompactOp *op=&s->records[i].op;
  if(op->opcode>=C_I32&&op->opcode<=C_I64+3){
   good=op->immediate>=0&&avz_fixed_register_offset(op->a,0)&&avz_fixed_register_offset(op->dst,1);
  }else if(i==s->count-1&&op->opcode==C_B&&!(op->aux&1)){
  }else if(i==s->count-1&&op->opcode==C_BCOND&&op->condition<=1){
  }else if(i==s->count-1&&(op->opcode==C_CBZ32||op->opcode==C_CBZ64)){
   good=avz_fixed_register_offset(op->a,0);
  }else good=avz_fixed_memory_op(op,NULL);
 }
 if(good){unsigned last=s->records[s->count-1].op.opcode;good=last==C_B||last==C_BCOND||last==C_CBZ32||last==C_CBZ64;}
 s->fixed_eligibility=good?1:2;return good;
}
static int avz_fixed_page_proof(const AVZNativeGuardWindow *g,uint64_t address,const uint64_t **token,uint64_t *version){
 uint64_t page=address>>12;
 if(g->source_version_token&&page==(g->pc_low>>12)){
  *token=g->source_version_token;*version=g->source_version_snapshot;
 }else{
  if(!g->page_proofs)return 0;
  const AVZNativeSourceProof *p=&g->page_proofs[avz_native_guard_proof_index(address)];
  if(p->lease!=g->proof_lease||p->page!=page||!p->version_token)return 0;
  *token=p->version_token;*version=p->version;
 }
 return __atomic_load_n(*token,__ATOMIC_ACQUIRE)==*version;
}
static __attribute__((noinline)) AVZFixedFrame *avz_native_fixed_prepare(AVZNativeExecutionContext *ctx,AVZCompactContinuation *c,AVZNativeHotStream *root,uint64_t pc,uint64_t flags,uint64_t remaining,uint64_t block_limit,const uint64_t *reset_token){
 const AVZNativeGuardWindow *g=ctx->guard_window;
 if(!avz_use_fixed_loop(ctx)||ctx->continuation!=c||!reset_token||*reset_token!=c->reset_epoch||
    !avz_native_guard_header_current(g)||!avz_native_guard_owner_current(ctx,c,g,flags)||ctx->cpu.halted||
    !root->serial_token||*root->serial_token!=root->serial||!avz_fixed_stream_eligible(root))return NULL;
 if(!ctx->fixed_graph_epoch)ctx->fixed_graph_epoch=1;
 if(root->fixed_reject_epoch==ctx->fixed_graph_epoch)return NULL;
 uint64_t code=*c->code_token,shared=c->shared_token?__atomic_load_n(c->shared_token,__ATOMIC_ACQUIRE):0;
 unsigned count=1;int transient=0;
 ctx->fixed_owners[0]=root;
 memset(ctx->fixed_nodes,0,sizeof(ctx->fixed_nodes));
 for(unsigned i=0;i<count;i++){
  AVZNativeHotStream *s=ctx->fixed_owners[i];AVZFixedBlock *node=&ctx->fixed_nodes[i];
  if(!s->serial_token||*s->serial_token!=s->serial||s->reset!=c->reset_epoch||s->cache!=c->cache)return NULL;
  uint64_t base=avz_native_decoded_block_pc(s->block);
  if(base>UINT64_MAX-4*s->count||(base&3))return NULL;
  if(g->has_signal_pc&&g->signal_pc>=base&&g->signal_pc<base+4*s->count)return NULL;
  node->count=s->count;node->pc=base;node->serial_token=s->serial_token;node->serial=s->serial;
  if(!avz_fixed_page_proof(g,base,&node->source_token0,&node->source_version0))return NULL;
  uint64_t last=base+4*(s->count-1);
  if((base>>12)!=(last>>12)&&!avz_fixed_page_proof(g,last,&node->source_token1,&node->source_version1))return NULL;
  for(size_t k=0;k<s->count;k++){
   const AVZNativeCompactOp *op=&s->records[k].op;
   AVZFixedOp *record=&ctx->fixed_ops[i][k];
   if(!avz_fixed_memory_op(op,&record->op))record->op=*op;
   record->handler=(uintptr_t)avz_fixed_dispatch_offsets+
                   (intptr_t)avz_fixed_dispatch_offsets[record->op.opcode];
  }
  node->ops=&ctx->fixed_ops[i][0].op;
  if(s->count==2&&s->records[0].op.opcode==C_I64&&s->records[1].op.opcode==C_B)node->pattern=1;
  else if(s->count==3&&s->records[0].op.opcode==C_I64&&s->records[1].op.opcode==C_I64+3&&s->records[2].op.opcode==C_BCOND&&s->records[2].op.condition==1)node->pattern=2;
  else if(s->count==2&&s->records[0].op.opcode==C_I64+3&&s->records[1].op.opcode==C_BCOND&&s->records[1].op.condition==1)node->pattern=3;
  const AVZNativeCompactOp *branch=&s->records[s->count-1].op;
  uint64_t taken=last+(int64_t)branch->immediate,fall=base+4*s->count;
  for(unsigned n=0;n<2;n++){
   const AVZNativeHotStreamEdge *edge=&s->next[n];
   if(!edge->target)continue;
   if(edge->reset!=c->reset_epoch||edge->code!=code||edge->shared!=shared||
      edge->current_el!=((flags>>2)&3)||!edge->target_serial_token||
      *edge->target_serial_token!=edge->target_serial){transient=1;continue;}
   /* Serial authorizes the first borrowed target-sidecar read. */
   AVZNativeHotStream *target=edge->target;
   if(target->cache!=c->cache||target->reset!=c->reset_epoch||target->serial!=edge->target_serial||
      target->count!=edge->count||!avz_fixed_stream_eligible(target))continue;
   if(g->has_signal_pc&&g->signal_pc>=edge->target_pc&&g->signal_pc<edge->target_pc+4*target->count){transient=1;continue;}
   unsigned j=0;for(;j<count;j++)if(ctx->fixed_owners[j]==target)break;
   if(j==count){if(count==8)continue;ctx->fixed_owners[count++]=target;}
   if(edge->target_pc==taken)node->taken=&ctx->fixed_nodes[j];
   if(branch->opcode!=C_B&&edge->target_pc==fall)node->fallthrough=&ctx->fixed_nodes[j];
  }
 }
 /* Require a genuine reachable cycle, so an acyclic cold prefix does not pay
  * for a leaf entry every time it returns to retained C. */
 unsigned reach[8]={0};
 for(unsigned i=0;i<count;i++){
  if(ctx->fixed_nodes[i].taken)reach[i]|=1u<<(ctx->fixed_nodes[i].taken-ctx->fixed_nodes);
  if(ctx->fixed_nodes[i].fallthrough)reach[i]|=1u<<(ctx->fixed_nodes[i].fallthrough-ctx->fixed_nodes);
 }
 for(unsigned k=0;k<count;k++)for(unsigned i=0;i<count;i++)if(reach[i]&(1u<<k))reach[i]|=reach[k];
 int cycle=0;for(unsigned i=0;i<count;i++)cycle|=!!(reach[i]&(1u<<i));
 if(!cycle){if(!transient)root->fixed_reject_epoch=ctx->fixed_graph_epoch;return NULL;}
 ctx->fixed_frame=(AVZFixedFrame){.context=ctx,.node=&ctx->fixed_nodes[0],.pc=pc,.pstate=flags,
  .remaining=remaining,.mapping_token=g->mapping_token,.mapping_snapshot=g->mapping_snapshot,
  .interrupt_token=g->execution_interrupt_token,.interrupt_snapshot=g->execution_interrupt_snapshot,
  .request_token=g->request_token,.request_snapshot=g->request_snapshot,.stop_token=g->stop_token,
  .reset_token=reset_token,.reset_snapshot=c->reset_epoch,.code_token=c->code_token,.code_snapshot=code,
  .shared_token=c->shared_token,.shared_snapshot=shared,.max_blocks=block_limit,.enabled_token=&g->enabled,
  .ram=c->ram};
 return &ctx->fixed_frame;
}
#endif
