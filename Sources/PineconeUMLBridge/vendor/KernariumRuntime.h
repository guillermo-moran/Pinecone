// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef KERNARIUM_RUNTIME_H
#define KERNARIUM_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#define KERNARIUM_RUNTIME_API_VERSION 43U

#if defined(__OBJC__)
@class MTKView;
typedef MTKView* KernariumMetalView;
#else
typedef void* KernariumMetalView;
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Pinecone's Linux subset of the pinned Kernarium runtime ABI.
 * Preserve the layout of version 43, including every unused slot.
 * See PROVENANCE.md for the source and compatibility requirements. */
enum {
    KERNARIUM_RUNTIME_GUEST_LINUX = 0,
    KERNARIUM_RUNTIME_TOUCH_MAXIMUM = 32767,
    KERNARIUM_RUNTIME_TOUCH_CONTACTS = 10,
};

/* The caller zero-initializes the request and supplies the root filesystem
 * and writable overlay for the signed kernel carried by the runtime. */
typedef struct kernarium_runtime_boot {
    uint32_t struct_size;
    uint32_t width;
    uint32_t height;
    uint32_t dots_per_inch;
    uint32_t guest_memory_mib;
    uint32_t guest_processor_count;
    uint32_t reserved_1;
    uint32_t auto_resize_guest;
    const char* rootfs_path;
    const char* overlay_path;
    const char* reserved_2;
    const char* reserved_3;
    uint32_t reserved_4;
    uint32_t gpu_budget_application_mib;
    uint32_t gpu_budget_engine_mib;
    uint32_t gpu_budget_headroom_mib;
    const char* reserved_5;
    const char* reserved_6;
    const char* session_record_path;
    uint32_t use_jit;
    uint32_t reserved_7;
    uint32_t reserved_8;
    const char* reserved_9;
    const char* reserved_10;
    const char* reserved_11;
} kernarium_runtime_boot;

typedef int (*kernarium_runtime_run_function)(
    KernariumMetalView view,
    const kernarium_runtime_boot* boot);

typedef void (*kernarium_runtime_request_stop_function)(void);

/* What the guest confirmed about the writeback of its own storage when sync,
 * quiesce or quiesce_resident returned, as uml_emulator_guest_storage states
 * it. Only CONFIRMED and NO_GUEST mean that nothing the host cannot see was
 * left dirty in the guest when the call returned: a caller says the guest's
 * storage is settled only for those two. The zero value claims nothing. */
enum {
    /* Nothing was reported: the call did not write the report, as when it
     * returned an error, so a report the caller zeroed still holds this. */
    KERNARIUM_RUNTIME_GUEST_STORAGE_NOT_REPORTED = 0,
    /* The guest ran sync(2) to its return and said so, in this call: it
     * answered the sync request, or its suspend reply stated that the
     * suspend's own sync had returned. A suspend reply that says nothing of
     * it, as an older kernel's, confirms nothing: the guest syncs on the way to
     * suspend only while /sys/power/sync_on_suspend is set. */
    KERNARIUM_RUNTIME_GUEST_STORAGE_CONFIRMED = 1,
    /* No guest was running, so there was nothing to settle. */
    KERNARIUM_RUNTIME_GUEST_STORAGE_NO_GUEST = 2,
    /* The guest was asked and did not confirm in time, or the host could not
     * ask because another lifecycle call or console request was busy. */
    KERNARIUM_RUNTIME_GUEST_STORAGE_UNCONFIRMED = 3,
    /* The guest refused the request, or its reply was no confirmation. */
    KERNARIUM_RUNTIME_GUEST_STORAGE_REFUSED = 4,
    /* A guest was running and its management console could not be reached. */
    KERNARIUM_RUNTIME_GUEST_STORAGE_UNREACHABLE = 5,
};
/* Whether the call put the guest to sleep. */
enum {
    /* The call does not suspend (sync), or nothing was asked. */
    KERNARIUM_RUNTIME_GUEST_SUSPENSION_NOT_ASKED = 0,
    /* The guest replied that it entered system suspend. */
    KERNARIUM_RUNTIME_GUEST_SUSPENSION_SUSPENDED = 1,
    /* The guest refused, or did not confirm that it slept: it may run. */
    KERNARIUM_RUNTIME_GUEST_SUSPENSION_NOT_SUSPENDED = 2,
};
/* What sync, quiesce and quiesce_resident report about the guest (runtime API
 * 43). The call writes it only when it returns 0 or more. */
typedef struct kernarium_runtime_settle {
    /* Set by the caller to sizeof the structure. */
    uint32_t struct_size;
    uint32_t reserved;
    /* A KERNARIUM_RUNTIME_GUEST_STORAGE_ value. */
    uint32_t guest_storage;
    /* A KERNARIUM_RUNTIME_GUEST_SUSPENSION_ value. */
    uint32_t guest_suspension;
} kernarium_runtime_settle;

/* Has the guest write its filesystems back, then flushes the guest's writable
 * host files. Safe to call from any thread while a guest runs, and reports the
 * number of files that could not be flushed: it says nothing of the guest.
 * `settle` (nullable; the caller sets struct_size) reports what the guest
 * confirmed. The call waits for the guest at most 3.5 s, and for a lifecycle
 * call in progress at most 1 s of that, whoever else is in the runtime; the
 * host files are flushed all the same, and the storage is UNCONFIRMED when the
 * guest did not reply in time. It fills `settle` with NO_GUEST when no guest
 * runs. Returns -EINVAL for a struct_size smaller than the structure, with
 * `settle` untouched, as for the calls below. */
typedef int (*kernarium_runtime_sync_function)(kernarium_runtime_settle* settle);
/* Leaves the guest safely abandonable: has it write its filesystems back,
 * trims its cold page cache once, enters full system suspend, then flushes
 * the host's own files. Pair it with resume. `settle` (nullable) reports
 * what the guest confirmed, as for sync, and whether it sleeps. The storage
 * is confirmed by the guest's reply to a writeback request of this call, or by
 * a suspend reply that states the suspend's own sync returned. A quiesce
 * waits for a lifecycle call in progress, which is itself bounded; each wait
 * for the guest is bounded: the first writeback 2 s,
 * the trim 3 s, the suspend 10 s (4 s more to abort one that does not
 * answer) and a final writeback after a suspend that failed 1.5 s. Returns
 * -EINVAL for a struct_size smaller than the structure, with `settle`
 * untouched. */
typedef int (*kernarium_runtime_quiesce_function)(kernarium_runtime_settle* settle);
/* quiesce for a host that must not write what it is short of: the same
 * order, result, report and struct_size rule, with the guest's RAM kept in the
 * process and no hibernation image written where a quiesce would have written
 * one. */
typedef int (*kernarium_runtime_quiesce_resident_function)(kernarium_runtime_settle* settle);
typedef void (*kernarium_runtime_resume_function)(void);
typedef void (*kernarium_runtime_send_touch_function)(
    uint32_t slot,
    uint32_t x,
    uint32_t y,
    int pressed);
/* Withdraw a contact in place of the release send_touch would give it. */
typedef void (*kernarium_runtime_cancel_touch_function)(uint32_t slot);
typedef void (*kernarium_runtime_send_key_function)(
    uint16_t code,
    int pressed);
typedef void (*kernarium_runtime_console_output_callback)(
    void* context,
    const void* buffer,
    size_t length);
typedef void (*kernarium_runtime_set_console_output_callback_function)(
    kernarium_runtime_console_output_callback callback,
    void* context);
typedef int (*kernarium_runtime_send_console_input_function)(
    const void* buffer,
    size_t length);
typedef int (*kernarium_runtime_set_gpu_hold_function)(int held);

/* Only functions called by the Alpine bridge are declared. The reserved
 * entries retain the pointer positions of unused version 43 functions. */
typedef struct kernarium_runtime_api {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t guest_page_size;
    uint32_t guest_flavor;
    kernarium_runtime_run_function run;
    kernarium_runtime_request_stop_function request_stop;
    kernarium_runtime_sync_function sync;
    kernarium_runtime_quiesce_function quiesce;
    kernarium_runtime_resume_function resume;
    kernarium_runtime_send_touch_function send_touch;
    kernarium_runtime_send_key_function send_key;
    kernarium_runtime_set_console_output_callback_function
        set_console_output_callback;
    kernarium_runtime_send_console_input_function send_console_input;
    kernarium_runtime_set_gpu_hold_function set_gpu_hold;
    void (*reserved_before_cancel[10])(void);
    kernarium_runtime_cancel_touch_function cancel_touch;
    kernarium_runtime_quiesce_resident_function quiesce_resident;
    void (*reserved_after_quiesce[15])(void);
} kernarium_runtime_api;

#if defined(__GNUC__)
#define KERNARIUM_RUNTIME_EXPORT __attribute__((visibility("default")))
#else
#define KERNARIUM_RUNTIME_EXPORT
#endif

KERNARIUM_RUNTIME_EXPORT
const kernarium_runtime_api* kernarium_runtime_get_api_v28(void);

#ifdef __cplusplus
}
#endif

#endif
