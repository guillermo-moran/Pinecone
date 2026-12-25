// SPDX-License-Identifier: GPL-2.0-or-later
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CONFIG_NR_CPUS 2
#define UM_NSEC_PER_SEC 1000000000ULL
#define panic(...) do { fprintf(stderr, __VA_ARGS__); abort(); } while (0)
enum um_irq_type { IRQ_READ, IRQ_WRITE };
struct uml_pt_regs { int unused; };

static unsigned guest_ipi_sequences[CONFIG_NR_CPUS];
static int cpu, ticks, masked, calls, edges, inject, enabled = 1;
static int descriptors[2];
static int uml_curr_cpu(void) { return cpu; }
static void os_set_thread_name(const char *name) {}
static int darwin_wake_idle_secondary(void) { return 0; }
static void darwin_ipi_poll(void) {}
static int darwin_timers_cooperative(void) { return enabled; }
static int darwin_mask_irqs_trace(void) { assert(!masked); masked = 1; return 0; }
static void darwin_restore_irqs_trace(int old) { masked = old; }
static void timer_handler(int sig, void *data, struct uml_pt_regs *regs) {
    assert(masked && sig == SIGALRM);
    ticks++;
}
static unsigned long long os_nsecs(void) {
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return now.tv_sec * UM_NSEC_PER_SEC + now.tv_nsec;
}
static void sigio_handler(int, void *, struct uml_pt_regs *, void *);
#include "smp.inc"
#include "irq.inc"
#include "timer.inc"

static void sigio_handler(int sig, void *p, struct uml_pt_regs *regs, void *unused) {
    assert(masked && sig == SIGIO);
    ++calls;
    int n = os_waiting_for_events_epoll();
    assert(n >= 0);
    for (int i = 0; i < n; i++) {
        char c;
        assert(os_epoll_get_data_pointer(i) == descriptors);
        assert(read(descriptors[0], &c, 1) == 1 && c == 'x');
        ++edges;
    }
    if (inject) {
        inject = 0;
        request_dispatch(0); /* Arrived after the owner's last read. */
    }
}

static void await_kick(int target, unsigned snapshot) {
    unsigned long long deadline = os_nsecs() + UM_NSEC_PER_SEC;
    while (__atomic_load_n(&guest_ipi_sequences[target], __ATOMIC_ACQUIRE) == snapshot) {
        assert(os_nsecs() < deadline);
        usleep(25);
    }
}

int main(void) {
    const unsigned int *sequence;
    unsigned before = darwin_ipi_guest_snapshot(&sequence);
    for (int i = 0; i < 1000; ++i) request_dispatch(0);
    assert(*sequence == before + 1 && darwin_irq_pending(0) && !darwin_irq_pending(1));
    enabled = 0;
    darwin_timer_poll(NULL);
    assert(!calls && darwin_irq_pending(0));
    enabled = 1;
    inject = 1;
    darwin_timer_poll(NULL);
    assert(calls == 1 && !ticks && !masked && darwin_irq_pending(0));
    darwin_timer_poll(NULL);
    assert(calls == 2 && !ticks && !darwin_irq_pending(0));
    cpu_timers[0].active = 1;
    cpu_timers[0].deadline_ns = os_nsecs() + UM_NSEC_PER_SEC;
    request_dispatch(0);
    darwin_timer_poll(NULL);
    assert(calls == 3 && !ticks && cpu_timers[0].active);
    cpu_timers[0].deadline_ns = os_nsecs();
    request_dispatch(0);
    darwin_timer_poll(NULL);
    darwin_timer_poll(NULL);
    assert(calls == 4 && ticks == 1 && !masked && !cpu_timers[0].active);
    request_dispatch(0);
    request_dispatch(1);
    assert(darwin_irq_dispatch(1, last_dispatch_ns + DARWIN_IRQ_TAKEOVER_NS - 1, NULL) == 0);
    assert(darwin_irq_pending(1));
    dispatch_owner = 1;
    darwin_timer_poll(NULL);
    assert(dispatch_missed && darwin_irq_pending(0));
    dispatch_owner = -1;
    darwin_timer_poll(NULL);
    assert(!dispatch_missed && !darwin_irq_pending(1));
    puts("PASS coalescing, owner contention, racing edge, inactive, early and expired timers");

    assert(pipe(descriptors) == 0 && os_setup_epoll() == 0);
    assert(os_add_epoll_fd(os_event_mask(IRQ_READ), descriptors[0], descriptors) == 0);
    unsigned old = __atomic_load_n(&guest_ipi_sequences[1], __ATOMIC_ACQUIRE);
    before = darwin_ipi_guest_snapshot(&sequence);
    unsigned long long start = os_nsecs();
    assert(write(descriptors[1], "x", 1) == 1);
    await_kick(0, before);
    unsigned long long primary = os_nsecs() - start;
    assert(primary >= DARWIN_IRQ_PRIMARY_GRACE_NS);
    await_kick(1, old);
    unsigned long long secondary = os_nsecs() - start;
    assert(secondary >= DARWIN_IRQ_TAKEOVER_NS);
    cpu = 1;
    darwin_timer_poll(NULL);
    assert(edges == 1 && !darwin_irq_pending(0));
    printf("Observed busy CPU0 kick %.3f ms, held-primary secondary kick %.3f ms\n",
           primary / 1e6, secondary / 1e6);

    cpu = 0;
    int queue = kqueue();
    struct kevent event;
    EV_SET(&event, DARWIN_IRQ_IDLE_WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    assert(kevent(queue, &event, 1, NULL, 0, NULL) == 0);
    assert(darwin_irq_idle_begin(queue)); /* Edge preceded idle entry. */
    darwin_irq_idle_end();
    for (int i = 0; i < 200; i++) {
        struct timespec timeout = {1, 0};
        if (!(i % 2)) assert(write(descriptors[1], "x", 1) == 1);
        int pending = darwin_irq_idle_begin(queue);
        if (i % 2) assert(write(descriptors[1], "x", 1) == 1);
        if (!pending) assert(kevent(queue, NULL, 0, &event, 1, &timeout) == 1);
        darwin_irq_idle_end();
        masked = 1;
        assert(darwin_irq_dispatch(0, os_nsecs(), NULL) == DARWIN_IRQ_HANDLED);
        masked = 0;
        assert(edges == i + 2);
    }
    assert(os_del_epoll_fd(descriptors[0]) == 0);
    os_close_epoll_fd();
    close(queue);
    close(descriptors[0]);
    close(descriptors[1]);
    puts("PASS translated sequence, busy fallback, 200 real kqueue wakeups and notifier shutdown");
}
