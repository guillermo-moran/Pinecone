#include "uml_darwin_static_mmu.h"
uint64_t fixture_guard_acquire(const uint64_t *token) {
    return __atomic_load_n(token, __ATOMIC_ACQUIRE);
}
int fixture_guard_current(const struct darwin_uml_static_execution_guard_view *lease,
    const struct darwin_uml_static_code_guard_view *page, uint64_t expected_version) {
    if(!lease->mapping_sequence||!lease->interrupt_sequence)return 0;
    if(fixture_guard_acquire(lease->mapping_sequence)!=lease->mapping_snapshot)return 0;
    if(fixture_guard_acquire(lease->interrupt_sequence)!=lease->interrupt_snapshot)return 0;
    return page->version&&fixture_guard_acquire(page->version)==expected_version;
}
