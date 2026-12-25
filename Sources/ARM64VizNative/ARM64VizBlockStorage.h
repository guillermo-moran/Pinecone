/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARM64VIZ_BLOCK_STORAGE_H
#define ARM64VIZ_BLOCK_STORAGE_H
#include "ARM64VizNative.h"
#define AVZ_NATIVE_BLOCK_STORAGE_HAS_STREAM_COUNT 1
#ifdef __cplusplus
extern "C" {
#endif
/* Private, one-way native adapter opt-in BEFORE the first decoded block.
 * The owner promises instruction callbacks cannot clear/recycle this cache;
 * invalidation is deferred to a checkpoint outside active decoded execution.
 * Default C callers retain stable per-slot raw instruction storage until cache
 * destruction. This changes storage only, not CPU semantics or cache keys. */
int avz_native_block_cache_enable_exact_payloads(AVZNativeBlockCache *);
/* Mandatory decode-storage allocation failed before installing the block.
 * Consumed once by the embedding as a host resource failure, never a guest
 * fetch exception. Optional speculative prefetch failure simply skips prefetch. */
int avz_native_block_cache_take_storage_failure(AVZNativeBlockCache *);
/* Stable until cache destruction; embedding pins cache for each run. */
const uint64_t *avz_native_block_cache_reset_epoch_token(const AVZNativeBlockCache *);
/* Diagnostic count of all currently allocated compact streams, including
 * streams marked ineligible for compact execution. This is not coverage. */
size_t avz_native_block_cache_compact_stream_count(const AVZNativeBlockCache *);
/* Private native exact-storage sidecar. Install succeeds only on a valid live
 * cache slot with no sidecar; ownership transfers only on success. Destructor
 * must not re-enter/mutate the cache. It runs exactly once at source retirement,
 * refill, clear or destruction. No sidecar survives its source serial lifetime.
 * Returned pointers are borrowed: serial/reset checks MUST precede dereference,
 * and the native owner must defer invalidation to execution-safe boundaries. */
void *avz_native_decoded_block_owned_stream(
    const AVZNativeBlockCache *, const AVZNativeDecodedBlock *);
int avz_native_decoded_block_install_owned_stream(
    AVZNativeBlockCache *, const AVZNativeDecodedBlock *,
    void *, void (*destroy)(void *));
#ifdef __cplusplus
}
#endif
#endif
