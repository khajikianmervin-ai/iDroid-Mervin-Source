// SPDX-License-Identifier: GPL-3.0-or-later
// Threads are suspended and resumed, as a garbage collector does, while they make calls, sleep,
// fault, start and end. Each must go on with the registers it had.
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { kWorkers = 6, kShort = 2, kSuspenders = 2 };
static atomic_int stop, wrong, go;
static atomic_long calls, suspends, ended;
static _Atomic(mach_port_t) ports[kWorkers + kShort];

static void work(unsigned seed, long rounds) {
    volatile uint64_t keep[32];
    for (int i = 0; i < 32; i++) keep[i] = seed * 1000003ull + (unsigned)i;
    for (long n = 0; (rounds < 0 || n < rounds) && !stop; n++) {
        switch ((n + seed) % 6) {
            case 0: mach_absolute_time(); break;
            case 1: if (getppid() < 0) wrong++; break;
            case 2: mach_port_deallocate(mach_task_self(), mach_thread_self()); break;
            case 3: usleep(50); break;
            case 4: {
                char *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
                for (int i = 0; i < 65536; i += 16384) p[i] = 1;
                munmap(p, 65536);
                break;
            }
            case 5: sched_yield(); break;
        }
        for (int i = 0; i < 32; i++)
            if (keep[i] != seed * 1000003ull + (unsigned)i) { wrong++; return; }
        calls++;
    }
}

static void *worker(void *a) {
    ports[(intptr_t)a] = pthread_mach_thread_np(pthread_self());
    work((unsigned)(intptr_t)a + 1, -1);
    return NULL;
}

static void *short_lived(void *a) {
    ports[(intptr_t)a] = pthread_mach_thread_np(pthread_self());
    work((unsigned)(intptr_t)a + 1, 40);
    ports[(intptr_t)a] = 0;
    return NULL;
}

static void *maker(void *a) {
    while (!stop) {
        pthread_t t;
        if (pthread_create(&t, NULL, short_lived, a)) continue;
        pthread_join(t, NULL);
        ended++;
    }
    return NULL;
}

static void *suspender(void *a) {
    unsigned s = (unsigned)(intptr_t)a + 77;
    while (!stop) {
        // The short-lived threads are not suspended: one that ends so would never be resumed.
        mach_port_t p = ports[(unsigned)rand_r(&s) % kWorkers];
        if (!p || thread_suspend(p) != KERN_SUCCESS) continue;
        arm_thread_state64_t st;
        mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
        thread_get_state(p, ARM_THREAD_STATE64, (thread_state_t)&st, &n);
        thread_resume(p);
        suspends++;
    }
    return NULL;
}

// Workers of the dispatch pool, which park and start again: every thread of the task but the
// suspender is stopped for a moment.
static void *pool_suspender(void *a) {
    const mach_port_t self = pthread_mach_thread_np(pthread_self());
    while (!stop) {
        thread_act_array_t t;
        mach_msg_type_number_t n;
        if (task_threads(mach_task_self(), &t, &n)) continue;
        for (mach_msg_type_number_t i = 0; i < n; i++) {
            if (t[i] != self && thread_suspend(t[i]) == KERN_SUCCESS) {
                arm_thread_state64_t st;
                mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT;
                thread_get_state(t[i], ARM_THREAD_STATE64, (thread_state_t)&st, &c);
                thread_resume(t[i]);
                suspends++;
            }
            mach_port_deallocate(mach_task_self(), t[i]);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)t, n * sizeof *t);
        usleep(200);
    }
    return a;
}

static void *dispatcher(void *a) {
    dispatch_group_t g = dispatch_group_create();
    unsigned s = 5;
    while (!stop) {
        for (int i = 0; i < 12; i++)
            dispatch_group_async(g, dispatch_get_global_queue(i % 3 ? QOS_CLASS_DEFAULT : QOS_CLASS_USER_INITIATED, 0),
                                 ^{ work(99, 6); });
        dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
        if (rand_r(&s) % 8 == 0) usleep(3000);  // the workers park
        ended++;
    }
    return a;
}

// Far more busy threads than processors: the one to be suspended may not run for a long while,
// and must not find a signal for each time it was asked to stop.
enum { kBusy = 400 };
static _Atomic(mach_port_t) busy_ports[kBusy];
static void *busy(void *a) {
    busy_ports[(intptr_t)a] = pthread_mach_thread_np(pthread_self());
    while (!go) usleep(10000);  // until every thread is made, which would take minutes else
    volatile uint64_t n = 0;
    while (!stop) n++;
    return NULL;
}

static void *busy_suspender(void *a) {
    unsigned s = (unsigned)(intptr_t)a + 3;
    while (!stop) {
        mach_port_t p = busy_ports[(unsigned)rand_r(&s) % kBusy];
        if (!p || thread_suspend(p) != KERN_SUCCESS) continue;
        thread_resume(p);
        suspends++;
    }
    return NULL;
}

int main(int argc, char **argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 5;
    pthread_t w[kWorkers], m[kShort], s[kSuspenders];
    for (intptr_t i = 0; i < kWorkers; i++) pthread_create(&w[i], NULL, worker, (void *)i);
    for (intptr_t i = 0; i < kShort; i++) pthread_create(&m[i], NULL, maker, (void *)(kWorkers + i));
    for (intptr_t i = 0; i < kSuspenders; i++) pthread_create(&s[i], NULL, suspender, (void *)i);
    pthread_t x[3];
    const int mode = argc > 2 ? atoi(argv[2]) : 7;
    if (mode & 1) pthread_create(&x[0], NULL, dispatcher, NULL);
    if (mode & 2) pthread_create(&x[1], NULL, pool_suspender, NULL);
    static pthread_t b[kBusy];
    if (mode & 4) {
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 65536);
        for (intptr_t i = 0; i < kBusy; i++) pthread_create(&b[i], &at, busy, (void *)i);
        pthread_create(&x[2], NULL, busy_suspender, NULL);
    }
    go = 1;
    const time_t end = time(NULL) + secs;
    while (time(NULL) < end) usleep(100000);
    stop = 1;
    for (int i = 0; i < 3; i++) if (mode & (1 << i)) pthread_join(x[i], NULL);
    for (int i = 0; i < kBusy && (mode & 4); i++) pthread_join(b[i], NULL);
    for (int i = 0; i < kSuspenders; i++) pthread_join(s[i], NULL);
    for (int i = 0; i < kWorkers; i++) pthread_join(w[i], NULL);
    for (int i = 0; i < kShort; i++) pthread_join(m[i], NULL);
    fprintf(stderr, "calls %ld, suspends %ld, threads ended %ld\n", calls, suspends, ended);
    if (wrong || !suspends) { printf("FAILED: %d wrong\n", wrong); return 1; }
    printf("done\n");
    return 0;
}
