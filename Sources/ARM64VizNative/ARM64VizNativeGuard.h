/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARM64VIZ_NATIVE_GUARD_H
#define ARM64VIZ_NATIVE_GUARD_H
#include "ARM64VizNative.h"
#ifdef __cplusplus
extern "C" {
#endif
enum { AVZ_NATIVE_GUARD_PROOF_COUNT = 256 };
/* The provider reserves the last idle epoch as an unbound-link value. */
#define AVZ_NATIVE_REVOCATION_ACTIVE_MASK UINT64_C(0xffff)
#define AVZ_NATIVE_REVOCATION_UNBOUND (UINT64_MAX & ~AVZ_NATIVE_REVOCATION_ACTIVE_MASK)
typedef struct AVZNativeSourceProof {
    uint64_t page;
    uint64_t lease;
    const uint64_t *version_token;
    uint64_t version;
} AVZNativeSourceProof;

static inline size_t avz_native_guard_proof_index(uint64_t address) {
    const uint64_t page = address >> 12;
    return (size_t)((page ^ (page >> 8)) & (AVZ_NATIVE_GUARD_PROOF_COUNT - 1));
}

/* Private, explicit native-owner contract. The mapping lease pins every token
 * until unbind. Only a proven native checkpoint may bind this descriptor;
 * unknown interrupt/boundary callbacks remain on the observable slow path.
 * enabled is release-stored after refresh and cleared at every latched exit.
 * C checks it at slice admission and on individually checked edges.
 * pc_high is INCLUSIVE and excludes two-page source
 * windows. key_template is the raw C chain key (pc ignored); current_el must
 * match the current architectural mode. Token pointers require lock-free
 * 64/32/8-bit atomic ABI storage supplied by the native owner. */
typedef struct AVZNativeGuardWindow {
    const uint64_t *mapping_token;
    const uint64_t *execution_interrupt_token;
    uint64_t mapping_snapshot;
    uint64_t execution_interrupt_snapshot;
    const uint32_t *request_token;
    uint32_t request_snapshot;
    const uint8_t *stop_token;
    const uint64_t *source_version_token;
    uint64_t source_version_snapshot;
    uint64_t pc_low,pc_high;
    uint64_t signal_pc;
    AVZNativeBlockKey key_template;
    uint8_t enabled;
    uint8_t has_signal_pc;
    /* Only entries stamped with this active lease may name borrowed tokens.
     * The owner updates the table synchronously on this CPU thread. */
    const AVZNativeSourceProof *page_proofs;
    uint64_t proof_lease;
    /* Optional provider-wide mapping, interrupt and executable-backing
     * publication token. A non-null token also certifies that this descriptor
     * is changed or disabled only by its owner at an observable boundary.
     * Low 16 bits count active publishers. Request/stop words remain separate. */
    const uint64_t *revocation_token;
} AVZNativeGuardWindow;
static inline void avz_native_guard_window_disable(AVZNativeGuardWindow *guard) {
    if(guard)__atomic_store_n(&guard->enabled,0,__ATOMIC_RELEASE);
}
void avz_native_execution_context_bind_guard_window(
    AVZNativeExecutionContext *, AVZNativeGuardWindow *);
/* The native owner must pair the execution context and cache for their
 * lifetime. Call before binding a guard with a new raw key template. */
void avz_native_execution_context_enable_resident_dispatch(
    AVZNativeExecutionContext *, AVZNativeBlockCache *, const AVZNativeBlockKey *);
uint64_t avz_native_execution_context_resident_entry_hits(const AVZNativeExecutionContext *);
#ifdef __cplusplus
}
#endif
#endif
