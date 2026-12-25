import ARM64VizNative

/// One execution context and its decoded blocks. Only package-internal hosts
/// can supply memory and system callbacks. Neither is owned by this object.
package final class NativeEngine {
    package let cache = avz_native_block_cache_create()
    package let context = avz_native_execution_context_create_full_system()

    package init() {}

    deinit {
        avz_native_execution_context_destroy(context)
        avz_native_block_cache_destroy(cache)
    }

    package func run(
        key: AVZNativeBlockKey,
        memory: OpaquePointer,
        initialStepLimit: UInt64,
        maxSteps: UInt64,
        maxBlocks: UInt64,
        checkpointInterval: UInt64,
        checkpoint: AVZNativeChainCheckpointCallback,
        checkpointContext: UnsafeMutableRawPointer?,
        systemCallbacks: Bool
    ) -> AVZNativeChainResult {
        var key = key
        let opaque = UnsafeMutableRawPointer(memory)
        return avz_native_execution_context_run_cached_chain_checkpointed_fast_memory(
            context, cache, &key, initialStepLimit, maxSteps, maxBlocks,
            checkpointInterval, checkpoint, checkpointContext,
            avz_native_fast_fetch_instruction, opaque,
            avz_native_fast_memory_read, avz_native_fast_memory_write,
            avz_native_fast_memory_can_access, avz_native_fast_memory_fill,
            systemCallbacks ? (avz_native_fast_read_system_register as AVZNativeSystemRegisterReadCallback) : nil,
            systemCallbacks ? (avz_native_fast_write_system_register as AVZNativeSystemRegisterWriteCallback) : nil,
            systemCallbacks ? (avz_native_fast_execute_system_instruction as AVZNativeSystemInstructionCallback) : nil,
            systemCallbacks ? (avz_native_fast_exception_return as AVZNativeExceptionReturnCallback) : nil,
            systemCallbacks ? (avz_native_fast_synchronous_exception as AVZNativeSynchronousExceptionCallback) : nil,
            systemCallbacks ? (avz_native_fast_wait as AVZNativeWaitCallback) : nil,
            opaque
        )
    }
}
