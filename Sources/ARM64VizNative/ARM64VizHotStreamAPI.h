/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARM64VIZ_HOT_STREAM_API_H
#define ARM64VIZ_HOT_STREAM_API_H
#include "ARM64VizNative.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { uint64_t entries,prepared,linked_blocks,instruction_handlers; } AVZNativeHotStreamStats;
AVZNativeHotStreamStats avz_native_execution_context_hot_stream_stats(const AVZNativeExecutionContext *);
uint64_t avz_native_execution_context_hot_revocable_slices(const AVZNativeExecutionContext *);
uint64_t avz_native_execution_context_hot_return_refills(const AVZNativeExecutionContext *);
typedef struct {uint64_t calls,blocks,instructions;} AVZNativeFixedLoopStats;
#if defined(AVZ_NATIVE_TEST_CONTROLS)
void avz_native_execution_context_set_hot_stream_disabled(AVZNativeExecutionContext *,int);
void avz_native_execution_context_set_fixed_loop_enabled(AVZNativeExecutionContext *,int);
#endif
AVZNativeFixedLoopStats avz_native_execution_context_fixed_loop_stats(const AVZNativeExecutionContext *);
#ifdef __cplusplus
}
#endif
#endif
