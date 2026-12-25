/* SPDX-License-Identifier: GPL-2.0-or-later
 * Exercise the patched functions with real libwayland queues and sockets.
 * Check immediate delivery first, then exercise the regular flush on EAGAIN.
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-server.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_seat.h>

static struct wlr_seat_client *seat_client_from_touch_resource(struct wl_resource *r) {
    return wl_resource_get_user_data(r);
}

static uint32_t timespec_to_msec(const struct timespec *ts) {
    return ts->tv_sec * 1000 + ts->tv_nsec / 1000000;
}

#include "wakeup-under-test.inc"

static void expect_empty(int fd) {
    char byte;
    assert(recv(fd, &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
}

static void expect_event(int fd, uint32_t id, uint16_t opcode, uint32_t size) {
    uint32_t words[3];
    assert(recv(fd, words, size, MSG_DONTWAIT) == (ssize_t)size);
    assert(words[0] == id && words[1] == (size << 16 | opcode));
    if (size == 12) assert(words[2] == 1234);
}

int main(void) {
    struct wl_display *display = wl_display_create();
    struct wlr_seat seat = {0};
    struct wlr_seat_client clients[2] = {0};
    struct wl_resource *touch[2];
    int peer[2];
    assert(display);
    wl_list_init(&seat.clients);
    for (int i = 0; i < 2; i++) {
        int pair[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        peer[i] = pair[1];
        clients[i].client = wl_client_create(display, pair[0]);
        assert(clients[i].client);
        wl_list_insert(&seat.clients, &clients[i].link);
        wl_list_init(&clients[i].touches);
        touch[i] = wl_resource_create(clients[i].client, &wl_touch_interface, 1, 0);
        assert(touch[i]);
        wl_resource_set_user_data(touch[i], &clients[i]);
        wl_list_insert(&clients[i].touches, wl_resource_get_link(touch[i]));
    }

    /* Pending traffic on the unrelated client must stay queued. */
    wl_touch_send_frame(touch[1]);
    clients[0].needs_touch_frame = true;
    wlr_seat_touch_send_frame(&seat);
    expect_event(peer[0], wl_resource_get_id(touch[0]), WL_TOUCH_FRAME, 8);
    assert(!clients[0].needs_touch_frame);
    wlr_seat_touch_send_frame(&seat);
    expect_empty(peer[0]);
    expect_empty(peer[1]);
    wlr_seat_touch_send_cancel(&seat, &clients[0]);
    expect_event(peer[0], wl_resource_get_id(touch[0]), WL_TOUCH_CANCEL, 8);

    struct wlr_surface surface = {0};
    surface.resource = wl_resource_create(clients[0].client, &wl_surface_interface, 1, 0);
    assert(surface.resource);
    wl_list_init(&surface.current.frame_callback_list);
    const struct timespec when = {.tv_sec = 1, .tv_nsec = 234000000};
    wl_touch_send_frame(touch[0]);
    wlr_surface_send_frame_done(&surface, &when);
    expect_empty(peer[0]);
    uint32_t ids[2];
    for (int i = 0; i < 2; i++) {
        struct wl_resource *cb = wl_resource_create(clients[0].client, &wl_callback_interface, 1, 0);
        assert(cb);
        wl_resource_set_implementation(cb, NULL, NULL, callback_handle_resource_destroy);
        ids[i] = wl_resource_get_id(cb);
        wl_list_insert(surface.current.frame_callback_list.prev, wl_resource_get_link(cb));
    }
    wlr_surface_send_frame_done(&surface, &when);
    assert(wl_list_empty(&surface.current.frame_callback_list));
    expect_event(peer[0], wl_resource_get_id(touch[0]), WL_TOUCH_FRAME, 8);
    for (int i = 0; i < 2; i++) expect_event(peer[0], ids[i], WL_CALLBACK_DONE, 12);
    expect_empty(peer[0]);
    expect_empty(peer[1]);

    /* Fill the second socket. Its early flush must neither stall another
     * client nor lose events when the display retries after backpressure. */
    int slow = wl_client_get_fd(clients[1].client);
    char padding[4096] = {0};
    size_t queued = 0;
    ssize_t n;
    while ((n = send(slow, padding, sizeof(padding), MSG_DONTWAIT)) > 0)
        queued += (size_t)n;
    assert(n == -1 && errno == EAGAIN && queued > 0);
    clients[0].needs_touch_frame = clients[1].needs_touch_frame = true;
    alarm(5);
    wlr_seat_touch_send_frame(&seat);
    expect_event(peer[0], wl_resource_get_id(touch[0]), WL_TOUCH_FRAME, 8);
    while (queued > 0) {
        size_t size = queued < sizeof(padding) ? queued : sizeof(padding);
        n = recv(peer[1], padding, size, MSG_DONTWAIT);
        assert(n > 0);
        queued -= (size_t)n;
    }
    wl_display_flush_clients(display);
    /* The isolation marker plus the newly completed frame, each once. */
    for (int i = 0; i < 2; i++)
        expect_event(peer[1], wl_resource_get_id(touch[1]), WL_TOUCH_FRAME, 8);
    expect_empty(peer[1]);
    alarm(0);
    wl_display_destroy_clients(display);
    wl_display_destroy(display);
    close(peer[0]);
    close(peer[1]);
    puts("Wayland touch, cancel, callbacks, idle, client isolation and backpressure passed");
}
