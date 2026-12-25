// SPDX-License-Identifier: GPL-2.0-or-later
// Embeds the public Kernarium runtime ABI pinned in vendor/PROVENANCE.md.
#include "PineconeUMLBridge.h"
#include "vendor/KernariumRuntime.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct pinecone_uml_session {
    const kernarium_runtime_api *api;
    kernarium_runtime_boot boot;
    pinecone_uml_console_callback callback;
    void *callback_context;
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    int active;
    int running;
    int stopped;
    int gpu_hold_mode;
    unsigned int operations;
};

static pthread_mutex_t runtime_mutex = PTHREAD_MUTEX_INITIALIZER;
static void *loaded_runtime;
static char *loaded_path;
static const kernarium_runtime_api *loaded_api;
static pinecone_uml_session *active_session;

// Native UML's early process-directed timer must never select a UIKit worker.
// This runs before main, so subsequently created application threads inherit it.
__attribute__((constructor)) static void isolate_guest_timer(void) {
    sigset_t blocked;
    if (sigemptyset(&blocked) != 0 || sigaddset(&blocked, SIGALRM) != 0 ||
        pthread_sigmask(SIG_BLOCK, &blocked, NULL) != 0) {
        static const char message[] = "Pinecone: could not isolate the native kernel timer\n";
        (void)write(STDERR_FILENO, message, sizeof(message) - 1);
        _exit(127);
    }
}

static int report_error(char *error, size_t size, int code, const char *message) {
    if (error && size) snprintf(error, size, "%s", message);
    return code;
}

static int valid_api(const kernarium_runtime_api *api) {
    // Check the prefix before accessing any function-pointer field.
    if (!api || api->abi_version != KERNARIUM_RUNTIME_API_VERSION ||
        api->struct_size < sizeof(*api) || api->guest_page_size != 4096 ||
        api->guest_flavor != KERNARIUM_RUNTIME_GUEST_LINUX) return 0;
    return api->run && api->request_stop && api->sync && api->quiesce &&
        api->resume && api->send_touch && api->send_key &&
        api->set_console_output_callback && api->send_console_input &&
        api->cancel_touch && api->quiesce_resident && api->set_gpu_hold;
}

static int load_runtime(const char *path,
                        const kernarium_runtime_api **result, char *error, size_t size) {
    pthread_mutex_lock(&runtime_mutex);
    if (loaded_runtime) {
        int matches = strcmp(path, loaded_path) == 0;
        if (matches) *result = loaded_api;
        pthread_mutex_unlock(&runtime_mutex);
        return matches ? 0 : report_error(error, size, -EBUSY,
            "A different native kernel runtime is already loaded. Relaunch Pinecone to switch runtimes.");
    }
    void *handle = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (!handle) {
        const char *message = dlerror();
        int status = report_error(error, size, -ENOENT, message ? message : "Cannot load runtime executable.");
        pthread_mutex_unlock(&runtime_mutex);
        return status;
    }
    const kernarium_runtime_api *(*get_api)(void) =
        (const kernarium_runtime_api *(*)(void))dlsym(handle, "kernarium_runtime_get_api_v28");
    const kernarium_runtime_api *api = get_api ? get_api() : NULL;
    static const char required_cpu[] = "Pinecone Alpine C userspace interpreter v2; ";
    const char *identity = dlsym(handle, "pinecone_c_engine_identity");
    if (!identity || strncmp(identity, required_cpu, sizeof(required_cpu) - 1) || !valid_api(api)) {
        dlclose(handle);
        pthread_mutex_unlock(&runtime_mutex);
        return report_error(error, size, -EPROTONOSUPPORT,
            "Runtime requires the Pinecone Alpine C engine, Kernarium API 43, 4 KiB guest pages, the Linux kernel and console/input entries.");
    }
    char *copy = strdup(path);
    if (!copy) {
        dlclose(handle);
        pthread_mutex_unlock(&runtime_mutex);
        return report_error(error, size, -ENOMEM, "Cannot retain runtime path.");
    }
    loaded_path = copy;
    loaded_runtime = handle;
    loaded_api = api;
    *result = api;
    pthread_mutex_unlock(&runtime_mutex);
    return 0;
}

static char *copy_optional(const char *value) { return value ? strdup(value) : NULL; }

int pinecone_uml_create(const pinecone_uml_configuration *configuration,
                       pinecone_uml_console_callback callback, void *context,
                       pinecone_uml_session **result, char *error, size_t error_size) {
    if (result) *result = NULL;
    if (!configuration || !result || !configuration->runtime_executable_path ||
        configuration->guest_flavor != KERNARIUM_RUNTIME_GUEST_LINUX ||
        configuration->memory_mib < 512 || configuration->memory_mib % 64 != 0 ||
        !configuration->processor_count || !configuration->width ||
        !configuration->height || !configuration->dots_per_inch ||
        !configuration->rootfs_path || !configuration->overlay_path) {
        return report_error(error, error_size, -EINVAL, "Invalid native kernel configuration.");
    }
    const kernarium_runtime_api *api = NULL;
    int status = load_runtime(configuration->runtime_executable_path, &api, error, error_size);
    if (status) return status;
    pinecone_uml_session *session = calloc(1, sizeof(*session));
    if (!session) return report_error(error, error_size, -ENOMEM, "Cannot allocate native kernel session.");
    session->api = api;
    session->callback = callback;
    session->callback_context = context;
    session->boot = (kernarium_runtime_boot){
        .struct_size = sizeof(kernarium_runtime_boot),
        .width = configuration->width,
        .height = configuration->height,
        .dots_per_inch = configuration->dots_per_inch,
        .guest_memory_mib = configuration->memory_mib,
        .guest_processor_count = configuration->processor_count,
        .use_jit = 0,
        .auto_resize_guest = 1,
        .rootfs_path = copy_optional(configuration->rootfs_path),
        .overlay_path = copy_optional(configuration->overlay_path),
        .session_record_path = copy_optional(configuration->session_record_path),
    };
    if (!session->boot.rootfs_path || !session->boot.overlay_path ||
        (configuration->session_record_path && !session->boot.session_record_path)) {
        free((void *)session->boot.rootfs_path);
        free((void *)session->boot.overlay_path);
        free((void *)session->boot.session_record_path);
        free(session);
        return report_error(error, error_size, -ENOMEM, "Cannot retain native kernel configuration.");
    }
    pthread_mutex_init(&session->mutex, NULL);
    pthread_cond_init(&session->condition, NULL);
    *result = session;
    return 0;
}

static void *deliver_stop(void *context) {
    pinecone_uml_session *session = context;
    pthread_mutex_lock(&session->mutex);
    while (session->running) {
        if (!session->stopped) {
            pthread_cond_wait(&session->condition, &session->mutex);
            continue;
        }
        pthread_mutex_unlock(&session->mutex);
        session->api->request_stop();
        pthread_mutex_lock(&session->mutex);
        // Admission to the upstream runtime may follow the first stop request.
        // Repeat until its synchronous run returns, so cancellation is retained.
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 20 * 1000 * 1000;
        if (deadline.tv_nsec >= 1000000000) {
            deadline.tv_nsec -= 1000000000;
            deadline.tv_sec++;
        }
        if (session->running) pthread_cond_timedwait(&session->condition, &session->mutex, &deadline);
    }
    pthread_mutex_unlock(&session->mutex);
    return NULL;
}

int pinecone_uml_run(pinecone_uml_session *session, void *metal_view) {
    if (!session || !metal_view) return -EINVAL;
    pthread_mutex_lock(&runtime_mutex);
    if (active_session) { pthread_mutex_unlock(&runtime_mutex); return -EBUSY; }
    pthread_mutex_lock(&session->mutex);
    if (session->stopped) {
        pthread_mutex_unlock(&session->mutex);
        pthread_mutex_unlock(&runtime_mutex);
        return -ECANCELED;
    }
    active_session = session;
    session->active = 1;
    session->running = 1;
    // No guest is admitted yet. Set the selected session's remembered gate
    // before run so an earlier guest's hold cannot leak into a new boot.
    session->api->set_gpu_hold(session->gpu_hold_mode);
    pthread_mutex_unlock(&session->mutex);
    pthread_mutex_unlock(&runtime_mutex);
    pthread_t stopper;
    int thread_status = pthread_create(&stopper, NULL, deliver_stop, session);
    int status;
    if (!thread_status) {
        session->api->set_console_output_callback(session->callback, session->callback_context);
        status = session->api->run(metal_view, &session->boot);
    } else {
        status = -thread_status;
    }
    pthread_mutex_lock(&session->mutex);
    session->running = 0;
    pthread_cond_broadcast(&session->condition);
    while (session->operations) pthread_cond_wait(&session->condition, &session->mutex);
    pthread_mutex_unlock(&session->mutex);
    if (!thread_status) session->api->set_console_output_callback(NULL, NULL);
    if (!thread_status) pthread_join(stopper, NULL);
    pthread_mutex_lock(&runtime_mutex);
    pthread_mutex_lock(&session->mutex);
    session->active = 0;
    pthread_mutex_unlock(&session->mutex);
    active_session = NULL;
    pthread_mutex_unlock(&runtime_mutex);
    return status;
}

void pinecone_uml_request_stop(pinecone_uml_session *session) {
    if (!session) return;
    pthread_mutex_lock(&session->mutex);
    session->stopped = 1;
    pthread_cond_broadcast(&session->condition);
    pthread_mutex_unlock(&session->mutex);
}

// Calls borrow the active run without holding a lock across an upstream call.
// A bounded suspend may take seconds; a stop must still be deliverable then.
static int begin_operation(pinecone_uml_session *session) {
    if (!session) return 0;
    pthread_mutex_lock(&session->mutex);
    int running = session->running && !session->stopped;
    if (running) session->operations++;
    pthread_mutex_unlock(&session->mutex);
    return running;
}

static void end_operation(pinecone_uml_session *session) {
    pthread_mutex_lock(&session->mutex);
    session->operations--;
    pthread_cond_broadcast(&session->condition);
    pthread_mutex_unlock(&session->mutex);
}

int pinecone_uml_send_console(pinecone_uml_session *session, const void *bytes, size_t length) {
    if (!session || (!bytes && length)) return -EINVAL;
    if (!begin_operation(session)) return -ENODEV;
    int result = session->api->send_console_input(bytes, length);
    end_operation(session);
    return result;
}

void pinecone_uml_send_touch(pinecone_uml_session *session, uint32_t slot,
                            uint32_t x, uint32_t y, int pressed) {
    if (!session || slot >= KERNARIUM_RUNTIME_TOUCH_CONTACTS ||
        x > KERNARIUM_RUNTIME_TOUCH_MAXIMUM || y > KERNARIUM_RUNTIME_TOUCH_MAXIMUM) return;
    if (!begin_operation(session)) return;
    session->api->send_touch(slot, x, y, pressed);
    end_operation(session);
}

void pinecone_uml_cancel_touch(pinecone_uml_session *session, uint32_t slot) {
    if (!session || slot >= KERNARIUM_RUNTIME_TOUCH_CONTACTS) return;
    if (!begin_operation(session)) return;
    session->api->cancel_touch(slot);
    end_operation(session);
}

void pinecone_uml_send_key(pinecone_uml_session *session, uint16_t code, int pressed) {
    if (!session) return;
    if (!begin_operation(session)) return;
    session->api->send_key(code, pressed);
    end_operation(session);
}

int pinecone_uml_quiesce_resident(pinecone_uml_session *session, pinecone_uml_settle *settle) {
    if (!settle) return -EINVAL;
    *settle = (pinecone_uml_settle){0};
    if (!begin_operation(session)) return -ENODEV;
    kernarium_runtime_settle report = {.struct_size = sizeof(report)};
    int result = session->api->quiesce_resident(&report);
    settle->guest_storage = report.guest_storage;
    settle->guest_suspension = report.guest_suspension;
    end_operation(session);
    return result;
}

void pinecone_uml_resume(pinecone_uml_session *session) {
    if (!begin_operation(session)) return;
    session->api->resume();
    end_operation(session);
}

int pinecone_uml_set_gpu_hold(pinecone_uml_session *session, int mode) {
    if (!session || mode < 0 || mode > 2) return -EINVAL;
    pthread_mutex_lock(&session->mutex);
    if (session->stopped) {
        pthread_mutex_unlock(&session->mutex);
        return -ECANCELED;
    }
    session->gpu_hold_mode = mode;
    if (!session->running) {
        pthread_mutex_unlock(&session->mutex);
        return -1;
    }
    session->operations++;
    pthread_mutex_unlock(&session->mutex);
    int result = session->api->set_gpu_hold(mode);
    end_operation(session);
    return result;
}

int pinecone_uml_destroy(pinecone_uml_session *session) {
    if (!session) return 0;
    pthread_mutex_lock(&runtime_mutex);
    pthread_mutex_lock(&session->mutex);
    int running = session->active;
    pthread_mutex_unlock(&session->mutex);
    if (running) {
        pthread_mutex_unlock(&runtime_mutex);
        return -EBUSY;
    }
    free((void *)session->boot.rootfs_path);
    free((void *)session->boot.overlay_path);
    free((void *)session->boot.session_record_path);
    pthread_cond_destroy(&session->condition);
    pthread_mutex_destroy(&session->mutex);
    free(session);
    pthread_mutex_unlock(&runtime_mutex);
    return 0;
}

uint32_t pinecone_uml_runtime_api_version(void) { return KERNARIUM_RUNTIME_API_VERSION; }
