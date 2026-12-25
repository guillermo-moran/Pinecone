// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef PINECONE_UML_BRIDGE_H
#define PINECONE_UML_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pinecone_uml_session pinecone_uml_session;
typedef void (*pinecone_uml_console_callback)(void *, const void *, size_t);

typedef struct pinecone_uml_configuration {
    uint32_t guest_flavor; // Must be zero (Linux).
    uint32_t memory_mib;
    uint32_t processor_count;
    uint32_t width;
    uint32_t height;
    uint32_t dots_per_inch;
    const char *runtime_executable_path;
    const char *rootfs_path;
    const char *overlay_path;
    const char *reserved_paths[2]; // Retain the ABI offset of session_record_path.
    const char *session_record_path;
} pinecone_uml_configuration;

typedef struct pinecone_uml_settle {
    uint32_t guest_storage;
    uint32_t guest_suspension;
} pinecone_uml_settle;

// The executable remains loaded until process exit, as required by Kernarium.
int pinecone_uml_create(const pinecone_uml_configuration *configuration,
                       pinecone_uml_console_callback callback, void *context,
                       pinecone_uml_session **result, char *error, size_t error_size);
int pinecone_uml_run(pinecone_uml_session *session, void *metal_view);
void pinecone_uml_request_stop(pinecone_uml_session *session);
int pinecone_uml_send_console(pinecone_uml_session *session, const void *bytes, size_t length);
void pinecone_uml_send_touch(pinecone_uml_session *session, uint32_t slot,
                            uint32_t x, uint32_t y, int pressed);
void pinecone_uml_cancel_touch(pinecone_uml_session *session, uint32_t slot);
void pinecone_uml_send_key(pinecone_uml_session *session, uint16_t code, int pressed);
int pinecone_uml_quiesce_resident(pinecone_uml_session *session, pinecone_uml_settle *settle);
void pinecone_uml_resume(pinecone_uml_session *session);
// mode 0 releases, 1 holds, 2 immediately holds and cancels a pending camera wait.
int pinecone_uml_set_gpu_hold(pinecone_uml_session *session, int mode);
// Destruction is refused while a run is active. Call after run has returned,
// with no other operations concurrently accessing this session.
int pinecone_uml_destroy(pinecone_uml_session *session);
uint32_t pinecone_uml_runtime_api_version(void);

#ifdef __cplusplus
}
#endif
#endif
