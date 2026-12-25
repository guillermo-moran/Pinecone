import ARM64VizNative

/// A single contiguous identity mapping. The engine caches translations for
/// full 4 KiB guest pages, regardless of the page size of the host.
final class FlatMemory {
    let base: UInt64
    let count: Int
    private let memory: OpaquePointer
    private let bytes: UnsafeMutablePointer<UInt8>
    private let cache: OpaquePointer

    init(base: UInt64, count: Int, cache: OpaquePointer) throws {
        guard count > 0, count % 4096 == 0, base % 4096 == 0,
              UInt64(count - 1) <= UInt64.max - base else {
            throw InterpreterError.invalidMemoryLayout
        }
        guard let memory = avz_guest_memory_create(count) else {
            throw InterpreterError.allocationFailed
        }
        self.memory = memory
        self.bytes = avz_guest_memory_bytes(memory)
        self.base = base
        self.count = count
        self.cache = cache
    }

    deinit {
        avz_guest_memory_destroy(memory)
    }

    func offset(of address: UInt64, count length: Int) throws -> Int {
        guard length >= 0, length <= count, address >= base,
              address - base <= UInt64(count - length) else {
            throw InterpreterError.invalidMemoryRange(address: address, count: length)
        }
        return Int(address - base)
    }

    func read(at address: UInt64, count length: Int) throws -> [UInt8] {
        let start = try offset(of: address, count: length)
        return Array(UnsafeBufferPointer(start: bytes + start, count: length))
    }

    func write(_ source: UnsafeRawBufferPointer, at address: UInt64) throws {
        let start = try offset(of: address, count: source.count)
        guard source.count > 0, let from = source.baseAddress else { return }
        UnsafeMutableRawPointer(bytes + start).copyMemory(from: from, byteCount: source.count)
        avz_guest_memory_note_write(memory, start, source.count)
        avz_native_block_cache_invalidate_physical_range(cache, address, UInt64(source.count))
    }

    func makeFastPath() throws -> OpaquePointer {
        guard let path = avz_native_memory_fast_path_create_flat(memory, base, cache) else {
            throw InterpreterError.allocationFailed
        }
        return path
    }

    func instruction(at address: UInt64) -> UInt32? {
        guard address % 4 == 0, let start = try? offset(of: address, count: 4) else { return nil }
        return UnsafeRawPointer(bytes + start).load(as: UInt32.self)
    }
}
