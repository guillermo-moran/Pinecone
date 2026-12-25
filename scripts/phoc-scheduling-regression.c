/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Compile Phoc's patched event handlers with a private test output. */
#include <glib.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <stdio.h>

struct wl_listener { int unused; };
struct wlr_output { bool enabled, frame_pending; };
typedef struct {
    struct wl_listener frame;
    struct wlr_output *wlr_output;
    guint repaint_id;
    gint64 ready_us, dispatch_us, last_frame_us;
    GSList *frame_callbacks;
    struct { int width, height; } *cutouts_texture;
    bool debug_damage;
} PhocOutput;
typedef PhocOutput PhocOutputPrivate;
typedef struct {
    gboolean (*callback)(void *, guint64, void *);
    void *animatable, *user_data;
} PhocOutputFrameCallbackInfo;
struct wlr_box { int x, y, width, height; };
static gint64 now_us;
static unsigned draws, callbacks;
#define g_get_monotonic_time() now_us
#define PHOC_OUTPUT(data) ((PhocOutput *)(data))
#define PHOC_OUTPUT_SELF(p) (p)
#define phoc_output_get_instance_private(p) (p)
#define wl_container_of(p, sample, member) ((PhocOutput *)((char *)(p) - G_STRUCT_OFFSET(PhocOutput, member)))
#define phoc_output_frame_callback_info_free(info) g_free(info)
#define phoc_output_damage_box(output, box) ((void)(box))
#define phoc_output_for_each_surface(...) ((void)0)
#define build_debug_damage_tracking(output) ((void)0)
#define wlr_output_schedule_frame(output) ((void)0)
#define phoc_output_draw(output) (++draws)

#include "repaint-under-test.inc"

static gboolean tick(void *output, guint64 last, void *data) {
    ++callbacks;
    return G_SOURCE_REMOVE;
}

int main(void) {
    struct wlr_output device = {.enabled = true};
    PhocOutput output = {.wlr_output = &device};
    PhocOutputFrameCallbackInfo *info = g_new0(PhocOutputFrameCallbackInfo, 1);
    info->callback = tick;
    output.frame_callbacks = g_slist_append(NULL, info);
    now_us = 100;
    phoc_output_handle_frame(&output.frame, NULL);
    const guint first = output.repaint_id;
    now_us += 20;
    phoc_output_handle_frame(&output.frame, NULL);
    g_assert_cmpuint(first, !=, 0);
    g_assert_cmpuint(output.repaint_id, ==, first);
    g_assert_cmpuint(draws, ==, 0);
    g_main_context_iteration(NULL, FALSE);
    g_assert_cmpuint(output.repaint_id, ==, 0);
    g_assert_cmpint(output.ready_us, ==, 100);
    g_assert_cmpint(output.dispatch_us, ==, 120);
    g_assert_cmpuint(callbacks, ==, 1);
    g_assert_cmpuint(draws, ==, 1);
    device.frame_pending = true;
    phoc_output_handle_frame(&output.frame, NULL);
    g_main_context_iteration(NULL, FALSE);
    device.frame_pending = false;
    device.enabled = false;
    phoc_output_handle_frame(&output.frame, NULL);
    g_main_context_iteration(NULL, FALSE);
    g_assert_cmpuint(draws, ==, 1);
    device.enabled = true;
    phoc_output_handle_frame(&output.frame, NULL);
    g_clear_handle_id(&output.repaint_id, g_source_remove);
    g_main_context_iteration(NULL, FALSE);
    g_assert_cmpuint(draws, ==, 1);
    phoc_output_handle_frame(&output.frame, NULL);
    g_main_context_iteration(NULL, FALSE);
    g_assert_cmpuint(draws, ==, 2);
    g_assert_cmpuint(callbacks, ==, 1);
    puts("PASS repaint coalescing, disabled output, pending flip, cancellation and re-arm");
}
