/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARM64VIZ_SPARSE_RAM_H
#define ARM64VIZ_SPARSE_RAM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Private native-kernel RAM bridge. The owner and its callbacks must outlive
 * this descriptor. All accesses are serialized by the owner's execution gate;
 * no pointer in this table may be dereferenced after that gate is released.
 * Call begin after gate admission on EVERY entry. Reset before changing owner
 * or backing identity. There is no global or thread-local descriptor state.
 *
 * A successful fill grants the requested permission for the ENTIRE containing
 * 4 KiB guest page, with contiguous, page-congruent host backing. Its permission
 * and backing must remain stable until gate release. Owners unable to guarantee
 * this must return NULL. Slow callbacks remain authoritative for faults,
 * unaligned/cross-page operations, and unsupported backing layouts. Executable
 * alias publication remains the owner's explicit cache-maintenance protocol. */
enum { AVZ_NATIVE_SPARSE_RAM_SLOTS = 256, AVZ_NATIVE_SPARSE_RAM_EPOCHS = 4096 };
/* Page bases leave twelve low tag bits for the execution-gate epoch.
 * Separate tags grant read and write access independently. */

typedef struct {
    uint64_t tag;
    uint8_t *base;
} AVZNativeSparseRAMLane;

typedef struct {
    AVZNativeSparseRAMLane read, write;
} AVZNativeSparseRAMPage;

typedef struct AVZNativeSparseRAM {
    void *owner;
    /* fill receives owner; slow callbacks receive this descriptor so the
     * adapter can recover owner consistently with other CPU callbacks. */
    uint8_t *(*fill)(void *, uint64_t, uint8_t, uint8_t);
    int (*slow_read)(void *, uint64_t, uint8_t, uint64_t *);
    int (*slow_write)(void *, uint64_t, uint8_t, uint64_t);
    uint64_t epoch;
    uint8_t tbi, enabled;
    /* Fill is a translation-only lookup. It can update the data TLB but
     * cannot observe CPU state, call into guest execution, or revoke a
     * borrowed mapping or code link. Required on both success and failure. */
    uint8_t fill_preserves_execution;
    AVZNativeSparseRAMPage pages[AVZ_NATIVE_SPARSE_RAM_SLOTS];
} AVZNativeSparseRAM;

static inline uint64_t avz_native_sparse_ram_tag(
    const AVZNativeSparseRAM *ram, uint64_t address) {
    return (address & ~UINT64_C(4095)) | ram->epoch;
}

static inline uint64_t avz_native_sparse_ram_address(AVZNativeSparseRAM *ram,
                                                    uint64_t address) {
    return ram->tbi ? address & UINT64_C(0x00ffffffffffffff) : address;
}

/* Keep the fixed-width prepared RAM hits in the instruction handlers. */
static inline __attribute__((always_inline)) uint8_t *
avz_native_sparse_ram_pointer(AVZNativeSparseRAM *ram, uint64_t address,
                              uint8_t width, int write) {
    if (!ram->enabled || (width != 1 && width != 2 && width != 4 && width != 8) ||
        (address & (width - 1)))
        return NULL;
    uint64_t page = address >> 12;
    AVZNativeSparseRAMPage *entry =
        &ram->pages[(page ^ (page >> 8)) & (AVZ_NATIVE_SPARSE_RAM_SLOTS - 1)];
    const AVZNativeSparseRAMLane *lane = write ? &entry->write : &entry->read;
    const uint64_t tag = avz_native_sparse_ram_tag(ram,address);
    return lane->tag == tag && lane->base ? lane->base + (address & 4095) : NULL;
}

/* Follow a successful RAM hit across two prepared transfers with the same
 * access permission and an aligned displacement. The borrowed pointer is
 * usable only before any observer, guest register write to the base, or
 * execution boundary. An address outside the page needs its own lookup. */
static inline uint8_t *avz_native_sparse_ram_follow_pointer(uint8_t *pointer,
                                                           uint64_t address,
                                                           int64_t displacement,
                                                           uint8_t width) {
    const uint64_t next_offset = (address & 4095) + (uint64_t)displacement;
    if (next_offset > 4096u - width)
        return NULL;
    return pointer + (ptrdiff_t)displacement;
}

static inline int avz_native_sparse_ram_try_read(AVZNativeSparseRAM *ram,
                                                uint64_t address, uint8_t width,
                                                uint64_t *value) {
    address = avz_native_sparse_ram_address(ram, address);
    uint8_t *pointer = avz_native_sparse_ram_pointer(ram, address, width, 0);
    if (!pointer)
        return 0;
    switch (width) {
    case 1: *value = __atomic_load_n(pointer, __ATOMIC_RELAXED); break;
    case 2: *value = __atomic_load_n((uint16_t *)pointer, __ATOMIC_RELAXED); break;
    case 4: *value = __atomic_load_n((uint32_t *)pointer, __ATOMIC_RELAXED); break;
    case 8: *value = __atomic_load_n((uint64_t *)pointer, __ATOMIC_RELAXED); break;
    }
    return 1;
}

static inline int avz_native_sparse_ram_try_write(AVZNativeSparseRAM *ram,
                                                 uint64_t address, uint8_t width,
                                                 uint64_t value) {
    address = avz_native_sparse_ram_address(ram, address);
    uint8_t *pointer = avz_native_sparse_ram_pointer(ram, address, width, 1);
    if (!pointer)
        return 0;
    switch (width) {
    case 1: __atomic_store_n(pointer, (uint8_t)value, __ATOMIC_RELAXED); break;
    case 2: __atomic_store_n((uint16_t *)pointer, (uint16_t)value, __ATOMIC_RELAXED); break;
    case 4: __atomic_store_n((uint32_t *)pointer, (uint32_t)value, __ATOMIC_RELAXED); break;
    case 8: __atomic_store_n((uint64_t *)pointer, value, __ATOMIC_RELAXED); break;
    }
    return 1;
}

void avz_native_sparse_ram_begin(AVZNativeSparseRAM *, uint8_t tbi);
void avz_native_sparse_ram_reset(AVZNativeSparseRAM *);
int avz_native_sparse_ram_read(void *, uint64_t, uint8_t, uint64_t *);
int avz_native_sparse_ram_write(void *, uint64_t, uint8_t, uint64_t);
int avz_native_sparse_ram_read32(AVZNativeSparseRAM *, uint64_t, uint64_t *);
int avz_native_sparse_ram_read64(AVZNativeSparseRAM *, uint64_t, uint64_t *);
int avz_native_sparse_ram_write32(AVZNativeSparseRAM *, uint64_t, uint64_t);
int avz_native_sparse_ram_write64(AVZNativeSparseRAM *, uint64_t, uint64_t);

/* Acquire a read proof for a normalized, naturally aligned address. */
uint8_t *avz_native_sparse_ram_refill_read64(AVZNativeSparseRAM *, uint64_t);

/* For lease-local fills only. Address is already normalized. */
uint8_t *avz_native_sparse_ram_refill_pointer(AVZNativeSparseRAM *, uint64_t,
                                            uint8_t width, uint8_t writing);

/* Cold-only leaves: caller already tested the current page/permission tag.
 * Do not repeat that initial lookup; fill may call the authoritative owner,
 * after which the newly granted page must be checked before direct access. */
int avz_native_sparse_ram_read_miss8(AVZNativeSparseRAM *, uint64_t, uint64_t *);
int avz_native_sparse_ram_read_miss16(AVZNativeSparseRAM *, uint64_t, uint64_t *);
int avz_native_sparse_ram_read_miss32(AVZNativeSparseRAM *, uint64_t, uint64_t *);
int avz_native_sparse_ram_read_miss64(AVZNativeSparseRAM *, uint64_t, uint64_t *);
int avz_native_sparse_ram_write_miss8(AVZNativeSparseRAM *, uint64_t, uint64_t);
int avz_native_sparse_ram_write_miss16(AVZNativeSparseRAM *, uint64_t, uint64_t);
int avz_native_sparse_ram_write_miss32(AVZNativeSparseRAM *, uint64_t, uint64_t);
int avz_native_sparse_ram_write_miss64(AVZNativeSparseRAM *, uint64_t, uint64_t);
#ifdef __cplusplus
}
#endif
#endif
