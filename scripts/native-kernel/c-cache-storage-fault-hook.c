/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Test-only allocator interception; production cache APIs and implementation
 * are unchanged. Include the allocator fixture without running its main. */
#define main pinecone_unused_storage_contract_main
#include "c-cache-storage-contracts.c"
#undef main
void pinecone_test_fail_next_payload(void) { fail_payload = 1; }
int pinecone_test_payload_failure_pending(void) { return fail_payload; }
