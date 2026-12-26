import ARM64VizNative

/// Owns one vCPU's Pinecone64 context and block cache. The VM owns the
/// memory session and checkpoint state for each synchronous call.
final class SystemExecutionContext {
    let cache = avz_native_block_cache_create()
    let context = avz_native_execution_context_create_full_system()

    deinit {
        avz_native_execution_context_destroy(context)
        avz_native_block_cache_destroy(cache)
    }

    func run(
        key: AVZNativeBlockKey,
        memory: OpaquePointer,
        initialStepLimit: UInt64,
        maxSteps: UInt64,
        maxBlocks: UInt64,
        checkpointInterval: UInt64,
        checkpoint: AVZNativeChainCheckpointCallback,
        checkpointContext: UnsafeMutableRawPointer
    ) -> AVZNativeChainResult {
        var key = key
        let opaque = UnsafeMutableRawPointer(memory)
        return avz_native_execution_context_run_cached_chain_checkpointed_fast_memory(
            context, cache, &key, initialStepLimit, maxSteps, maxBlocks,
            checkpointInterval, checkpoint, checkpointContext,
            avz_native_fast_fetch_instruction, opaque,
            avz_native_fast_memory_read, avz_native_fast_memory_write,
            avz_native_fast_memory_can_access, avz_native_fast_memory_fill,
            avz_native_fast_read_system_register,
            avz_native_fast_write_system_register,
            avz_native_fast_execute_system_instruction,
            avz_native_fast_exception_return,
            avz_native_fast_synchronous_exception,
            avz_native_fast_wait,
            opaque
        )
    }
}
