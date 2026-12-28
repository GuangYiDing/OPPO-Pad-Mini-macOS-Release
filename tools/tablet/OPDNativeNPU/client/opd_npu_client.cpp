// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone C++17 client. The daemon includes only this private wire contract.
#include "opd_npu_client.h"
#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <servers/bootstrap.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

namespace opd_ipc {
constexpr unsigned maxPlan = 32 + 2048 * (32 + 68);
inline constexpr unsigned maxRegions = 64, maxGraphs = 64;
enum Method { Open = 0x4f500100, Info, Alloc, Free, Load, Run, Unload, Close };
struct Request {
    mach_msg_header_t head;
    uint32_t abi, id;
    uint64_t value; // allocation size or absolute deadline (monotonic ns)
    uint32_t nin, nout;
    opd_npu_span spans[15];
    // Load appends the plan, copied into the recipient's private message.
};
struct Response {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
    int32_t error;
    uint32_t id;
    uint64_t bytes;
    opd_npu_client_info info;
    opd_npu_run_stats stats;
};
inline uint64_t now() { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }
inline const char *serviceName() {
#if OPD_NPU_SIMULATOR
    const char *name = getenv("OPD_NPU_SERVICE");
    return name && *name ? name : OPD_NPU_CLIENT_SERVICE ".sim";
#else
    return OPD_NPU_CLIENT_SERVICE;
#endif
}
} // namespace opd_ipc

#ifndef OPD_NPU_WIRE_ONLY
using namespace opd_ipc;

struct opd_npu_client {
    pthread_mutex_t lock;
    mach_port_t session;
    opd_npu_region regions[maxRegions];
    opd_npu_client *next;
    unsigned users;
};

namespace {
pthread_mutex_t registry = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t drained = PTHREAD_COND_INITIALIZER;
opd_npu_client *clients;

// Closing removes the handle before draining the current user. Waiters never
// touch a freed mutex, and unrelated clients may run while one is blocked.
struct Guard {
    opd_npu_client *c = nullptr;
    bool locked = false;
    explicit Guard(opd_npu_client *p, bool tryOnly = false) {
        pthread_mutex_lock(&registry);
        for (auto *it = clients; it; it = it->next) {
            if (it == p) { c = p; ++c->users; break; }
        }
        pthread_mutex_unlock(&registry);
        if (!c) return;
        if (tryOnly) locked = !pthread_mutex_trylock(&c->lock);
        else {
            pthread_mutex_lock(&c->lock);
            locked = true;
        }
    }
    ~Guard() {
        if (!c) return;
        if (locked) pthread_mutex_unlock(&c->lock);
        pthread_mutex_lock(&registry);
        if (!--c->users) pthread_cond_broadcast(&drained);
        pthread_mutex_unlock(&registry);
    }
};

int exchange(mach_port_t dest, Method op, Request &request, uint32_t n,
             Response &reply, uint64_t deadline) {
    if (!dest) return EPIPE;
    mach_port_t port = 0;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    if (!port) return ENOMEM;
    request.abi = OPD_NPU_CLIENT_ABI;
    request.head = {MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                    n, dest, port, MACH_PORT_NULL, op};
    auto kr = mach_msg(&request.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, n, 0, 0, 0, 0);
    struct { Response r; mach_msg_max_trailer_t trailer; } buf{};
    if (!kr) {
        uint64_t t = now();
        auto wait = t < deadline ? (deadline - t + 999999) / 1000000 : 0;
        kr = mach_msg(&buf.r.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(buf), port,
                      static_cast<mach_msg_timeout_t>(wait), 0);
    }
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    if (kr == MACH_SEND_TIMED_OUT || (op == Open && kr == MACH_RCV_TIMED_OUT)) return EAGAIN;
    // Only the daemon knows that FastRPC actually sent the job. A broken
    // reply channel cannot authorize reusing possibly in-flight buffers.
    if (kr) return EPIPE;
    const auto &r = buf.r;
    bool complex = r.head.msgh_bits & MACH_MSGH_BITS_COMPLEX;
    bool expectsPort = (op == Open || op == Alloc) && !r.error;
    if (r.head.msgh_id != int(op) || r.head.msgh_size != sizeof(Response) ||
        complex != expectsPort || r.head.msgh_remote_port ||
        (complex && (r.body.msgh_descriptor_count != 1 || r.port.type != MACH_MSG_PORT_DESCRIPTOR ||
                     r.port.disposition != MACH_MSG_TYPE_PORT_SEND || !MACH_PORT_VALID(r.port.name)))) {
        mach_msg_destroy(&buf.r.head);
        return EPIPE;
    }
    reply = r;
    return r.error;
}

int call(opd_npu_client *p, Method op, Request &q, Response &r, uint32_t n = sizeof(Request)) {
    if (!p || !p->session) return EPIPE;
    // The job budget ends at q.value. Allow the owner to deliver its queue
    // rejection or confirmed DSP timeout without racing the Mach receive.
    const uint64_t replyBy = op == Run ? q.value + 50 * NSEC_PER_MSEC : now() + 5 * NSEC_PER_SEC;
    int e = exchange(p->session, op, q, n, r, replyBy);
    if (e == EPIPE || e == ETIMEDOUT) {
        mach_port_deallocate(mach_task_self(), p->session);
        p->session = 0;
    }
    return e;
}

struct Connect {
    dispatch_semaphore_t ready;
    uint64_t deadline;
    unsigned refs;
    int error;
    mach_port_t session;
};

void drop(Connect *s) {
    if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL)) return;
    if (s->session) mach_port_deallocate(mach_task_self(), s->session);
    dispatch_release(s->ready);
    free(s);
}

void lookup(void *context) {
    auto *s = static_cast<Connect *>(context);
    mach_port_t service = 0;
    s->error = EPIPE;
    if (!bootstrap_look_up(bootstrap_port, serviceName(), &service)) {
        Request q{};
        Response r{};
        s->error = exchange(service, Open, q, sizeof(q), r, s->deadline);
        if (!s->error) s->session = r.port.name;
        mach_port_deallocate(mach_task_self(), service);
    }
    dispatch_semaphore_signal(s->ready);
    drop(s);
}
void unmap(opd_npu_region &r) {
    if (r.ptr) mach_vm_deallocate(mach_task_self(), reinterpret_cast<uintptr_t>(r.ptr), r.bytes);
    r = {};
}
} // namespace

int opd_npu_client_open(opd_npu_client **out) {
    if (!out) return EINVAL;
    *out = nullptr;
    // bootstrap_look_up itself may wait on launchd, so bound the entire handshake.
    auto limit = dispatch_time(DISPATCH_TIME_NOW, 49000000);
    auto *s = static_cast<Connect *>(calloc(1, sizeof(Connect)));
    if (!s) return ENOMEM;
    s->ready = dispatch_semaphore_create(0);
    s->deadline = now() + 49000000;
    s->refs = 2;
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), s, lookup);
    int e = dispatch_semaphore_wait(s->ready, limit) ? EAGAIN : s->error;
    if (!e) {
        auto *p = static_cast<opd_npu_client *>(calloc(1, sizeof(opd_npu_client)));
        if (!p || pthread_mutex_init(&p->lock, nullptr)) {
            free(p);
            e = ENOMEM;
        } else {
            p->session = s->session;
            s->session = 0;
            pthread_mutex_lock(&registry);
            p->next = clients;
            clients = p;
            pthread_mutex_unlock(&registry);
            *out = p;
        }
    }
    drop(s);
    return e;
}

int opd_npu_client_get_info(opd_npu_client *c, opd_npu_client_info *info) {
    if (!info) return EINVAL;
    Guard g(c);
    Request q{};
    Response r{};
    int e = call(g.c, Info, q, r);
    if (!e) *info = r.info;
    return e;
}

int opd_npu_client_alloc(opd_npu_client *c, uint64_t bytes, opd_npu_region *out) {
    if (!out || !bytes) return EINVAL;
    *out = {};
    Guard g(c);
    if (!g.c) return EPIPE;
    for (auto &slot : c->regions) {
        if (slot.id) continue;
        Request q{};
        Response r{};
        q.value = bytes;
        int e = call(c, Alloc, q, r);
        if (e) return e;
        mach_vm_address_t base = 0;
        auto kr = mach_vm_map(mach_task_self(), &base, r.bytes, 0, VM_FLAGS_ANYWHERE, r.port.name,
                              0, false, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
                              VM_INHERIT_NONE);
        mach_port_deallocate(mach_task_self(), r.port.name);
        if (kr) {
            q.id = r.id;
            call(c, Free, q, r);
            return ENOMEM;
        }
        *out = slot = {reinterpret_cast<void *>(base), bytes, r.id, 0};
        return 0;
    }
    return ENOMEM;
}

void opd_npu_client_free(opd_npu_client *c, opd_npu_region *region) {
    if (!region) return;
    Guard g(c);
    if (!g.c) return;
    for (auto &slot : c->regions) {
        if (slot.id && slot.id == region->id && slot.ptr == region->ptr) {
            Request q{};
            Response r{};
            q.id = slot.id;
            unmap(slot);
            *region = {};
            call(c, Free, q, r);
            break;
        }
    }
}

int opd_npu_client_load(opd_npu_client *c, const void *plan, size_t n, const opd_npu_span *spans,
                        uint32_t nin, uint32_t nout, uint32_t *graph) {
    if (!plan || !n || n > maxPlan || n % 4 || !spans || !graph ||
        !nout || nin > 15 || nout > 15 - nin) return EINVAL;
    *graph = 0;
    Guard g(c);
    auto *q = static_cast<Request *>(calloc(1, sizeof(Request) + n));
    if (!q) return ENOMEM;
    q->nin = nin;
    q->nout = nout;
    memcpy(q->spans, spans, (nin + nout) * sizeof(*spans));
    memcpy(q + 1, plan, n);
    Response r{};
    int e = call(g.c, Load, *q, r, sizeof(*q) + n);
    free(q);
    if (!e) *graph = r.id;
    return e;
}

int opd_npu_client_run(opd_npu_client *c, uint32_t graph, uint32_t timeout, opd_npu_run_stats *stats) {
    if (!graph || !timeout || timeout > 30000) return EINVAL;
    Request q{};
    Response r{};
    q.id = graph;
    uint64_t start = now();
    q.value = start + timeout * 1000000ULL;
    Guard g(c, true);
    if (!g.c) return EPIPE;
    if (!g.locked || now() >= q.value) return EAGAIN;
    if (!g.c->session) return EPIPE;
    int e = call(g.c, Run, q, r);
    if (stats) {
        *stats = r.stats;
        stats->total_us = (now() - start) / 1000;
    }
    return e;
}

void opd_npu_client_unload(opd_npu_client *c, uint32_t graph) {
    Guard g(c);
    Request q{};
    Response r{};
    q.id = graph;
    call(g.c, Unload, q, r);
}

void opd_npu_client_close(opd_npu_client *c) {
    pthread_mutex_lock(&registry);
    auto **it = &clients;
    while (*it && *it != c) it = &(*it)->next;
    if (!*it) { pthread_mutex_unlock(&registry); return; }
    *it = c->next;
    while (c->users) pthread_cond_wait(&drained, &registry);
    pthread_mutex_unlock(&registry);
    for (auto &r : c->regions) unmap(r);
    if (c->session) mach_port_deallocate(mach_task_self(), c->session); // no-senders
    pthread_mutex_destroy(&c->lock);
    free(c);
}
#endif
