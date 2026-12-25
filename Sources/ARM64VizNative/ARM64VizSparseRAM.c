/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ARM64VizSparseRAM.h"
#include "ARM64VizHotMemory.h"

void avz_native_sparse_ram_reset(AVZNativeSparseRAM *ram) {
    memset(ram->pages, 0, sizeof(ram->pages));
    ram->epoch = 1;
}

void avz_native_sparse_ram_begin(AVZNativeSparseRAM *ram, uint8_t tbi) {
    ram->tbi = tbi;
    if (++ram->epoch == AVZ_NATIVE_SPARSE_RAM_EPOCHS)
        avz_native_sparse_ram_reset(ram);
}

static uint8_t *fill(AVZNativeSparseRAM *ram, uint64_t address, uint8_t width,
                     int writing) {
    if (!ram->enabled || (width != 1 && width != 2 && width != 4 && width != 8) ||
        (address & (width - 1)))
        return NULL;
    uint8_t *host = ram->fill(ram->owner, address, width, writing);
    if (!host || (((uintptr_t)host & 4095) != (address & 4095)))
        return NULL;
    uint64_t page = address >> 12;
    AVZNativeSparseRAMPage *entry =
        &ram->pages[(page ^ (page >> 8)) & (AVZ_NATIVE_SPARSE_RAM_SLOTS - 1)];
    AVZNativeSparseRAMLane *lane = writing ? &entry->write : &entry->read;
    *lane = (AVZNativeSparseRAMLane){
        .tag=avz_native_sparse_ram_tag(ram,address),
        .base=host - (address & 4095)
    };
    return host;
}

uint8_t *avz_native_sparse_ram_refill_pointer(AVZNativeSparseRAM *ram,
                                            uint64_t address, uint8_t width,
                                            uint8_t writing) {
    return fill(ram, address, width, writing);
}

uint8_t *avz_native_sparse_ram_refill_read64(AVZNativeSparseRAM *ram,
                                            uint64_t address) {
    fill(ram,address,8,0);
    return avz_native_sparse_ram_pointer(ram,address,8,0);
}

int avz_native_sparse_ram_read(void *opaque, uint64_t address, uint8_t width,
                               uint64_t *value) {
    AVZNativeSparseRAM *ram = opaque;
    address = avz_native_sparse_ram_address(ram, address);
    if (avz_native_sparse_ram_try_read(ram, address, width, value))
        return 1;
    fill(ram, address, width, 0);
    if (avz_native_sparse_ram_try_read(ram, address, width, value))
        return 1;
    return ram->slow_read(ram, address, width, value);
}

int avz_native_sparse_ram_write(void *opaque, uint64_t address, uint8_t width,
                                uint64_t value) {
    AVZNativeSparseRAM *ram = opaque;
    address = avz_native_sparse_ram_address(ram, address);
    if (avz_native_sparse_ram_try_write(ram, address, width, value))
        return 1;
    fill(ram, address, width, 1);
    if (avz_native_sparse_ram_try_write(ram, address, width, value))
        return 1;
    return ram->slow_write(ram, address, width, value);
}

/* Keep page-table temporaries out of ALU register allocation, including LTO. */
__attribute__((noinline)) int avz_native_sparse_ram_read32(
    AVZNativeSparseRAM *ram, uint64_t address, uint64_t *value) {
    address = avz_native_sparse_ram_address(ram, address);
    uint8_t *pointer = avz_native_sparse_ram_pointer(ram, address, 4, 0);
    if (pointer) {
        *value = __atomic_load_n((uint32_t *)pointer, __ATOMIC_RELAXED);
        return 1;
    }
    return avz_native_sparse_ram_read(ram, address, 4, value);
}

__attribute__((noinline)) int avz_native_sparse_ram_read64(
    AVZNativeSparseRAM *ram, uint64_t address, uint64_t *value) {
    address = avz_native_sparse_ram_address(ram, address);
    uint8_t *pointer = avz_native_sparse_ram_pointer(ram, address, 8, 0);
    if (pointer) {
        *value = __atomic_load_n((uint64_t *)pointer, __ATOMIC_RELAXED);
        return 1;
    }
    return avz_native_sparse_ram_read(ram, address, 8, value);
}

__attribute__((noinline)) int avz_native_sparse_ram_write32(
    AVZNativeSparseRAM *ram, uint64_t address, uint64_t value) {
    address = avz_native_sparse_ram_address(ram, address);
    uint8_t *pointer = avz_native_sparse_ram_pointer(ram, address, 4, 1);
    if (pointer) {
        __atomic_store_n((uint32_t *)pointer, (uint32_t)value, __ATOMIC_RELAXED);
        return 1;
    }
    return avz_native_sparse_ram_write(ram, address, 4, value);
}

__attribute__((noinline)) int avz_native_sparse_ram_write64(
    AVZNativeSparseRAM *ram, uint64_t address, uint64_t value) {
    address = avz_native_sparse_ram_address(ram, address);
    uint8_t *pointer = avz_native_sparse_ram_pointer(ram, address, 8, 1);
    if (pointer) {
        __atomic_store_n((uint64_t *)pointer, value, __ATOMIC_RELAXED);
        return 1;
    }
    return avz_native_sparse_ram_write(ram, address, 8, value);
}

/* Keep the pair leaf out of the compact loop's register allocation, including
 * LTO. Only an already-authorized full page can enter this path. */
static uint8_t *pair_pointer(AVZNativeSparseRAM *ram, uint64_t address,
                             uint8_t width, int writing) {
    if (!ram || (width != 4 && width != 8))
        return NULL;
    address = avz_native_sparse_ram_address(ram, address);
    if ((address & 4095) > 4096u - 2u * width)
        return NULL;
    return avz_native_sparse_ram_pointer(ram, address, width, writing);
}
__attribute__((noinline))
int avz_native_sparse_ram_read_pair_hit(AVZNativeSparseRAM *ram,
    uint64_t address, uint8_t width, uint64_t *first, uint64_t *second) {
    if (!first || !second)
        return 0;
    uint8_t *pointer = pair_pointer(ram, address, width, 0);
    if (!pointer)
        return 0;
    uint64_t a, b;
    if (width == 4) {
        a = __atomic_load_n((uint32_t *)pointer, __ATOMIC_RELAXED);
        b = __atomic_load_n((uint32_t *)(pointer + 4), __ATOMIC_RELAXED);
    } else {
        a = __atomic_load_n((uint64_t *)pointer, __ATOMIC_RELAXED);
        b = __atomic_load_n((uint64_t *)(pointer + 8), __ATOMIC_RELAXED);
    }
    *first = a;
    *second = b;
    return 1;
}
__attribute__((noinline))
int avz_native_sparse_ram_write_pair_hit(AVZNativeSparseRAM *ram,
    uint64_t address, uint8_t width, uint64_t first, uint64_t second) {
    uint8_t *pointer = pair_pointer(ram, address, width, 1);
    if (!pointer)
        return 0;
    if (width == 4) {
        __atomic_store_n((uint32_t *)pointer, (uint32_t)first, __ATOMIC_RELAXED);
        __atomic_store_n((uint32_t *)(pointer + 4), (uint32_t)second, __ATOMIC_RELAXED);
    } else {
        __atomic_store_n((uint64_t *)pointer, first, __ATOMIC_RELAXED);
        __atomic_store_n((uint64_t *)(pointer + 8), second, __ATOMIC_RELAXED);
    }
    return 1;
}

/* The hot handler has already rejected the RAM cache entry. */
#define MISS_READ(width) \
__attribute__((noinline)) int avz_native_sparse_ram_read_miss##width( \
    AVZNativeSparseRAM *ram, uint64_t address, uint64_t *value) { \
    address=avz_native_sparse_ram_address(ram,address); \
    fill(ram,address,width/8,0); \
    if(avz_native_sparse_ram_try_read(ram,address,width/8,value))return 1; \
    return ram->slow_read(ram,address,width/8,value); \
}
#define MISS_WRITE(width) \
__attribute__((noinline)) int avz_native_sparse_ram_write_miss##width( \
    AVZNativeSparseRAM *ram, uint64_t address, uint64_t value) { \
    address=avz_native_sparse_ram_address(ram,address); \
    fill(ram,address,width/8,1); \
    if(avz_native_sparse_ram_try_write(ram,address,width/8,value))return 1; \
    return ram->slow_write(ram,address,width/8,value); \
}
MISS_READ(8)
MISS_READ(16)
MISS_READ(32)
MISS_READ(64)
MISS_WRITE(8)
MISS_WRITE(16)
MISS_WRITE(32)
MISS_WRITE(64)
#undef MISS_READ
#undef MISS_WRITE
