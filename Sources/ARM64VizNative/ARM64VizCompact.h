/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARM64VIZ_COMPACT_H
#define ARM64VIZ_COMPACT_H
/* Private native-kernel binding. This is not an architectural CPU field or an
 * alternative public execution engine. The owner holds the native mapping gate,
 * provides authoritative sparse-memory callbacks, and rebinds after every load. */
#include "ARM64VizNative.h"
#include "ARM64VizSparseRAM.h"
#ifdef __cplusplus
extern "C" {
#endif
void avz_native_execution_context_bind_sparse_ram(
    AVZNativeExecutionContext *, AVZNativeSparseRAM *);
/* Cumulative successful selection of a plain mapped prefix from a trace whose
 * semantic marker belongs outside that prefix. Preserved across CPU loads;
 * the owner may sample deltas for optional diagnostics. Not a retired count. */
uint64_t avz_native_execution_context_semantic_slice_bypasses(
    const AVZNativeExecutionContext *);
#ifdef __cplusplus
}
#endif
#endif
