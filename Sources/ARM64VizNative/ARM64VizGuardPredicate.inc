/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Shared predicate stages. Header is checked before borrowing any page token.
 * The native hot owner may cache only capability/key across opaque-free blocks. */
/* Within an admitted slice, the owner and required pointers remain bound.
 * Their live sequence values still have to match before borrowing a page. */
static inline int avz_native_guard_requests_current(const AVZNativeGuardWindow *g){
    return (!g->request_token||__atomic_load_n(g->request_token,__ATOMIC_ACQUIRE)==g->request_snapshot)&&
           (!g->stop_token||!__atomic_load_n(g->stop_token,__ATOMIC_ACQUIRE));
}
static inline int avz_native_guard_revocation_idle(uint64_t stamp){
    return (stamp&AVZ_NATIVE_REVOCATION_ACTIVE_MASK)==0&&stamp!=AVZ_NATIVE_REVOCATION_UNBOUND;
}
static __attribute__((always_inline)) inline int avz_native_guard_header_matches(const AVZNativeGuardWindow *g,int bound){
    if((!bound&&!g)||!__atomic_load_n(&g->enabled,__ATOMIC_ACQUIRE))return 0;
    if((!bound&&!g->mapping_token)||__atomic_load_n(g->mapping_token,__ATOMIC_ACQUIRE)!=g->mapping_snapshot)return 0;
    if((!bound&&!g->execution_interrupt_token)||__atomic_load_n(g->execution_interrupt_token,__ATOMIC_ACQUIRE)!=g->execution_interrupt_snapshot)return 0;
    return avz_native_guard_requests_current(g);
}
static __attribute__((always_inline)) inline int avz_native_guard_header_current(const AVZNativeGuardWindow *g){
    return avz_native_guard_header_matches(g,0);
}
static __attribute__((always_inline)) inline int avz_native_guard_owner_current(AVZNativeExecutionContext *context,AVZCompactContinuation *c,const AVZNativeGuardWindow *g,uint64_t flags){
    if(!context->cpu.cache_preserving_callbacks||context->sparse_ram!=c->ram||!context->sparse_ram||!context->sparse_ram->enabled)return 0;
    const AVZNativeBlockKey *key=c->key_template;
    if(g->key_template.sctlr_el1!=key->sctlr_el1||g->key_template.tcr_el1!=key->tcr_el1||
       g->key_template.ttbr0_el1!=key->ttbr0_el1||g->key_template.ttbr1_el1!=key->ttbr1_el1||
       g->key_template.current_el!=((flags>>2)&3))return 0;
    return 1;
}
/* Return a proof only while the caller holds the validated mapping lease. */
static __attribute__((always_inline)) inline const uint64_t *avz_native_guard_source_token(
    const AVZNativeGuardWindow *g,uint64_t pc,uint64_t *version){
    if ((pc & 3) || (g->has_signal_pc && pc == g->signal_pc))
        return NULL;
    if (pc >= g->pc_low && pc <= g->pc_high) {
        *version = g->source_version_snapshot;
        return g->source_version_token;
    }
    if (!g->page_proofs || (pc & 4095) > 4096 - 4 * AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS)
        return NULL;
    const AVZNativeSourceProof *proof = &g->page_proofs[avz_native_guard_proof_index(pc)];
    if (proof->lease != g->proof_lease || proof->page != (pc >> 12)) return NULL;
    *version = proof->version;
    return proof->version_token;
}
static __attribute__((always_inline)) inline int avz_native_guard_source_current(const AVZNativeGuardWindow *g,uint64_t pc){
    uint64_t version;
    const uint64_t *token = avz_native_guard_source_token(g,pc,&version);
    return token && __atomic_load_n(token,__ATOMIC_ACQUIRE) == version;
}
static __attribute__((always_inline)) inline int avz_native_guard_window_accepts_impl(AVZNativeExecutionContext *context,AVZCompactContinuation *c,uint64_t pc,uint64_t flags){
 const AVZNativeGuardWindow *g=context->guard_window;
 const uint64_t *token=g?g->revocation_token:NULL;
 const uint64_t stamp=token?__atomic_load_n(token,__ATOMIC_ACQUIRE):0;
 return avz_native_guard_revocation_idle(stamp)&&avz_native_guard_header_current(g)&&
        avz_native_guard_owner_current(context,c,g,flags)&&avz_native_guard_source_current(g,pc)&&
        (!token||__atomic_load_n(token,__ATOMIC_ACQUIRE)==stamp);
}
