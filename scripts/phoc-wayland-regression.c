/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Exercise the patched Wayland source with real GLib fd readiness. */
#include <glib.h>
#include <stdio.h>
#include <unistd.h>

struct wl_event_loop { int fd; };
typedef struct { GSource source; struct wl_event_loop *display; } WaylandEventSource;

static unsigned batches, flushed, idle, prepared, entering;
static int result, cost;
static gint64 now;
#define g_get_monotonic_time() now
#define wl_display_get_event_loop(d) (d)
#define wl_event_loop_get_fd(l) ((l)->fd)
static void wl_display_flush_clients(struct wl_event_loop *loop) { flushed++; }
static void wl_event_loop_dispatch_idle(struct wl_event_loop *loop) { idle++; }
static int wl_event_loop_dispatch(struct wl_event_loop *loop, int timeout) {
    g_assert_cmpint(timeout, ==, 0);
    g_assert_cmpuint(entering, ==, 1);
    g_assert_cmpuint(flushed, ==, batches + 1);
    ++batches;
    now += cost;
    return result;
}
static void pinecone_trace_prepared(void) { ++prepared; }
static void pinecone_trace_dispatch_begin(void) { g_assert_cmpuint(entering++, ==, 0); }
static void pinecone_trace_dispatch_end(void) { g_assert_cmpuint(entering--, ==, 1); }

#include "wayland-under-test.inc"

static void check(int fd, int duration, int status, unsigned expected) {
    struct wl_event_loop loop = {fd};
    WaylandEventSource source = { .display = &loop };
    int timeout = 0;
    idle = prepared = batches = flushed = 0;
    cost = duration;
    result = status;
    g_assert_false(wayland_event_source_prepare(&source.source, &timeout));
    g_assert_cmpint(timeout, ==, -1);
    g_assert_cmpuint(idle, ==, 1);
    g_assert_cmpuint(prepared, ==, 1);
    g_assert_true(wayland_event_source_dispatch(&source.source, NULL, NULL));
    g_assert_cmpuint(batches, ==, expected);
    g_assert_cmpuint(flushed, ==, expected + 1);
    g_assert_cmpuint(entering, ==, 0);
}

int main(void) {
    int fds[2];
    g_assert_cmpint(pipe(fds), ==, 0);
    check(fds[0], 0, 0, 1);
    g_assert_cmpint(write(fds[1], "x", 1), ==, 1);
    check(fds[0], 999, 0, 2);  /* Still readable after two batches. */
    check(fds[0], 1000, 0, 1);
    check(fds[0], 0, -1, 1);
    close(fds[0]);
    close(fds[1]);
    puts("PASS Wayland flush order, readiness, batch cap, time budget and error return");
}
