// SPDX-License-Identifier: BSD-2-Clause-Patent
// QuRT semaphore ABI and persistent pthread pool adapted from
// sqlsec/Snapdragon-Hackintosh eaa3489, tools/cdsp-npu/npu_skel.c.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#include "pool.h"
#include "phase.h"
#include "thread_probe.h"

// Use the shell's QuRT-backed pthreads: no dependency on a private
// qurt_thread_attr_t layout. The caller already owns worker zero's HVX lock.
#define IMPORT __attribute__((visibility("default")))
extern int pthread_create(uint32_t *, const void *, void *(*)(void *), void *) IMPORT;
extern int pthread_join(uint32_t, void **) IMPORT;
extern int pthread_attr_init(void *) IMPORT;
extern int pthread_attr_setstacksize(void *, uint32_t) IMPORT;
extern int pthread_attr_destroy(void *) IMPORT;
extern void qurt_sem_init_val(uint32_t *, uint16_t) IMPORT;
extern void qurt_sem_destroy(uint32_t *) IMPORT;
extern int qurt_sem_down(uint32_t *) IMPORT;
extern int qurt_sem_add(uint32_t *, uint32_t) IMPORT;
extern int qurt_hvx_lock(int) IMPORT;
extern int qurt_hvx_get_mode(void) IMPORT;
extern uint32_t qurt_thread_get_id(void) IMPORT;
static ThreadProbe report;
static uint32_t arrived, released;
static void rendezvous(unsigned id, unsigned nt, void *ctx) {
    (void)ctx;
    if (id && qurt_thread_get_id() == report.worker[0].id) return;
    unsigned n = __atomic_add_fetch(&arrived, 1, __ATOMIC_ACQ_REL);
    unsigned peak = __atomic_load_n(&report.peak, __ATOMIC_ACQUIRE);
    while (peak < n &&
           !__atomic_compare_exchange_n(&report.peak, &peak, n, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    }
    uint64_t start = HAP_perf_get_time_us();
    if (n == nt) __atomic_store_n(&released, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&released, __ATOMIC_ACQUIRE) && HAP_perf_get_time_us() - start < 2000)
        __asm__ volatile("pause(#64)");
    __atomic_sub_fetch(&arrived, 1, __ATOMIC_ACQ_REL);
}
extern int qurt_hvx_unlock(void) IMPORT;

typedef struct {
    uint32_t thread, start, done;
    uint32_t ready, completed;
} Worker;
static Worker workers[MAX_WORKERS];
static unsigned count, active;
static BandFn task;
static void *context;

static void *workerMain(void *arg) {
    Worker *w = arg;
    unsigned id = w - workers;
    for (;;) {
        qurt_sem_down(&w->start);
        if (!__atomic_load_n(&w->ready, __ATOMIC_ACQUIRE)) break;
        // QuRT's try-lock returns 255 on all five worker threads on V81.
        // Acquire normally; a worker releases before the dispatcher joins.
        if (task == rendezvous) {
            report.worker[id].id = qurt_thread_get_id();
            report.worker[id].before = qurt_hvx_get_mode();
        }
        int lock = qurt_hvx_lock(1);
        if (task == rendezvous) {
            report.worker[id].lock = lock;
            report.worker[id].after = qurt_hvx_get_mode();
        }
        bool ran = lock == 0;
        if (ran) {
            task(id, active, context);
            qurt_hvx_unlock();
        }
        __atomic_store_n(&w->completed, ran, __ATOMIC_RELEASE);
        qurt_sem_add(&w->done, 1);
    }
    return NULL;
}

void poolStart(unsigned units) {
    if (count) return;
    count = 1;
    uint64_t attr[16] = {0};
    report.requested = units;
    if ((report.init = pthread_attr_init(attr))) return;
    if (!(report.stack = pthread_attr_setstacksize(attr, 32768))) {
        while (count < minimum(units, MAX_WORKERS)) {
            Worker *w = &workers[count];
            qurt_sem_init_val(&w->start, 0);
            qurt_sem_init_val(&w->done, 0);
            if ((report.create = pthread_create(&w->thread, attr, workerMain, w))) {
                qurt_sem_destroy(&w->start);
                qurt_sem_destroy(&w->done);
                break;
            }
            ++count;
        }
    }
    pthread_attr_destroy(attr);
}

unsigned parallel(unsigned jobs, BandFn fn, void *ctx) {
    if (!jobs) return 0;
    unsigned n = minimum(one(count), jobs);
    if (n == 1) {
        fn(0, 1, ctx);
        return 1;
    }
    task = fn;
    context = ctx;
    active = n;
    for (unsigned i = 1; i < n; ++i) {
        __atomic_store_n(&workers[i].ready, 1, __ATOMIC_RELEASE);
        qurt_sem_add(&workers[i].start, 1);
    }
    unsigned granted = 1;
    fn(0, n, ctx);
    uint32_t wait = phaseStart();
    for (unsigned i = 1; i < n; ++i) {
        qurt_sem_down(&workers[i].done);
        if (__atomic_load_n(&workers[i].completed, __ATOMIC_ACQUIRE))
            ++granted;
        else
            fn(i, n, ctx);
    }
    PHASE_END(wait, join_us);
    return granted;
}

void poolStop(void) {
    for (unsigned i = 1; i < count; ++i) {
        Worker *w = &workers[i];
        __atomic_store_n(&w->ready, 0, __ATOMIC_RELEASE);
        qurt_sem_add(&w->start, 1);
        pthread_join(w->thread, NULL);
        qurt_sem_destroy(&w->start);
        qurt_sem_destroy(&w->done);
    }
    count = 0;
}

void probeThreads(ThreadProbe *out) {
    report.created = count;
    report.worker[0].id = qurt_thread_get_id();
    report.worker[0].after = qurt_hvx_get_mode();
    arrived = released = report.peak = 0;
    report.granted = parallel(MAX_WORKERS, rendezvous, NULL);
    *out = report;
}
