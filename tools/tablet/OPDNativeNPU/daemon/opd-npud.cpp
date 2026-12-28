// SPDX-License-Identifier: BSD-2-Clause-Patent
// Each connection is a fresh send right. No client supplies a PID, host
// address or DMA offset. There is at most one queued job per session.
#define OPD_NPU_WIRE_ONLY
#include "../client/opd_npu_client.cpp"
#include "Backend.h"
#include "Counters.h"
#include <mach/notify.h>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <unistd.h>

using namespace opd_ipc;
namespace npud {
namespace {
constexpr unsigned maxClients = 32;
constexpr uint64_t second = 1000000000ULL;
std::atomic<unsigned> clients, regionCount, graphCount, usedBytes, started, finished, errors;
std::atomic<uint64_t> watchdog;
dispatch_queue_t worker;
// Wait outside the serial owner. A short deadline behind a long job can
// expire here without ever queuing a dispatch that might run later.
dispatch_semaphore_t runSlot;
Backend device;
alignas(2048) uint8_t vtcm[8u << 20]; // descriptor validation only; never executed
Plan decoder;                         // used only on the serial queue

// Only the serial owner touches the demand clock. Bootstrap Info is a
// counters query, not a request to power up the DSP.
uint64_t lastDemand = 0;
constexpr uint64_t demandWindow = 10 * second;

void opened(void *) {
    lastDemand = now();
    device.start(worker);
}

void maintenanceTick(void *) {
    // IDLE also uses the transport. Never block the serial owner on a
    // caller that is waiting to enter that very queue.
    if (dispatch_semaphore_wait(runSlot, DISPATCH_TIME_NOW)) return;
    if (clients || (lastDemand && now() - lastDemand < demandWindow)) device.start(worker);
    device.idle();
    dispatch_semaphore_signal(runSlot);
}

struct Session {
    mach_port_t port = 0;
    Region regions[maxRegions]{};
    Graph graphs[maxGraphs]{};
    uint32_t next = 1, planBytes = 0;
    uint64_t arrived = 0;
    Request *q = nullptr;
    Response r{};

    Region *region(unsigned id) {
        for (auto &slot : regions) if (slot.id == id) return &slot;
        return nullptr;
    }
    Graph *graph(unsigned id) {
        for (auto &slot : graphs) if (slot.id == id) return &slot;
        return nullptr;
    }
    void unload(Graph &g) {
        planBytes -= g.clientBytes();
        g = {};
        --graphCount;
    }
    void release(Region &slot) {
        for (auto &g : graphs) {
            if (!g.id) continue;
            for (auto span : g.spans) if (span.region == slot.id) { unload(g); break; }
        }
        --regionCount;
        usedBytes -= slot.mapped;
        device.allocated -= slot.mapped;
        device.release(slot);
        slot = {};
    }
    int allocate() {
        if (!q->value) return EINVAL;
        Region *slot = region(0);
        if (!slot || q->value > capacity - device.allocated) return ENOMEM;
        Region tmp{};
        tmp.size = q->value;
        tmp.mapped = (tmp.size + vm_page_mask) & ~vm_page_mask;
        if (tmp.mapped > capacity - device.allocated) return ENOMEM;
        mach_port_t mem = 0;
        *slot = tmp;
        int e = device.allocate(*slot, mem);
        if (e) { *slot = {}; return e; }
        ++regionCount;
        usedBytes += tmp.mapped;
        device.allocated += tmp.mapped;
        r.port.name = mem;
        r.bytes = tmp.mapped;
        r.id = slot->id = next++;
        return 0;
    }
    int load() {
        uint32_t n = q->head.msgh_size - sizeof(*q);
        if (!q->nout || q->nin > 15 || q->nout > 15 - q->nin || n > maxPlan) return EINVAL;
        if (n > (4u << 20) - planBytes) return ENOMEM;
        Graph *slot = graph(0);
        if (!slot) return ENOMEM;
        Graph g;
        auto *start = reinterpret_cast<uint8_t *>(q + 1);
        g.plan.reserve(n + sizeof(OpdNpuJobTail));
        g.plan.assign(start, start + n);
        g.args[0].buf = {g.plan.data(), n};
        Header &h = decoder.hdr;
        if (readPlanHeader(&h, g.args[0].buf) ||
            n != sizeof(Header) + sizeof(Tensor) * h.n_tensors + sizeof(Op) * h.n_ops)
            return ENOTSUP;
        auto *tensors = reinterpret_cast<Tensor *>(g.plan.data() + sizeof(Header));
        const uint32_t count = q->nin + q->nout;
        bool referenced[16]{};
        for (uint32_t i = 0; i < h.n_tensors; ++i) {
            auto &t = tensors[i];
            if (t.loc != X1E_NPU_TLOC_EXT_BUF) continue;
            if (!t.ext_idx || t.ext_idx > count) return ENOTSUP;
            referenced[t.ext_idx] = true;
        }
        // D3 places scratch among inputs. FastRPC must see writable scratch
        // after all read-only arguments. Rewrite only the private tensor table.
        uint32_t index[16]{}, used = 0;
        for (unsigned pass = 0; pass < 2; ++pass) {
            for (unsigned i = 0; i < count; ++i) {
                const auto s = q->spans[i];
                bool scratch = s.use == OPD_NPU_SPAN_SCRATCH;
                if (i < q->nin ? !(scratch || s.use == OPD_NPU_SPAN_IN || s.use == OPD_NPU_SPAN_CONST)
                               : s.use != OPD_NPU_SPAN_OUT) return EINVAL;
                if ((scratch || i >= q->nin) != bool(pass)) continue;
                Region *m = region(s.region);
                if (!s.region || !m || !s.bytes || s.offset % 128 || s.offset > m->size ||
                    s.bytes > m->size - s.offset) return EINVAL;
                if (scratch && !referenced[i + 1]) continue;
                g.regions[used] = m;
                g.spans[used] = s;
                index[i + 1] = ++used;
                g.args[used].buf = {m->ptr + s.offset, s.bytes};
            }
            if (!pass) g.nin = used + 1;
        }
        g.nout = used + 1 - g.nin;
        for (unsigned i = 0; i < h.n_tensors; ++i) {
            auto &t = tensors[i];
            if (t.loc == X1E_NPU_TLOC_EXT_BUF) t.ext_idx = index[t.ext_idx];
        }
        if (resolvePlan(&decoder, g.args, g.nin, g.nout, {vtcm, sizeof(vtcm)})) return ENOTSUP;
        for (unsigned i = 0; i < h.n_ops; ++i) {
            if (!decoder.ops[i].opcode || decoder.ops[i].opcode > X1E_NPU_GOP_BGRA8_TO_NCHW_F16)
                return ENOTSUP;
        }
        // Seal only after validation. A client-supplied trailer was
        // rejected by the exact plan size check above.
        if (!sealJob(g.plan, g.spans, g.nin, g.nout, q->nout)) return EINVAL;
        g.args[0].buf = {g.plan.data(), uint32_t(g.plan.size())};
        ++graphCount;
        planBytes += g.clientBytes();
        r.id = g.id = next++;
        *slot = std::move(g);
        return 0;
    }
    int handle() {
        auto op = q->head.msgh_id;
        if (op == Info) {
            lastDemand = now();
            r.info = device.info;
            r.info.arena_free = device.available();
            return 0;
        }
        if (!next) return EPIPE;
        if (op == Free || op == Unload) {
            if (!q->id) return EINVAL;
            if (op == Free) {
                if (auto *slot = region(q->id)) release(*slot);
            } else if (auto *g = graph(q->id)) unload(*g);
            return 0;
        }
        if (device.info.state == OPD_NPU_FAILED) return EPIPE;
        if (device.info.state != OPD_NPU_READY) return EAGAIN;
        if (op == Alloc) return allocate();
        if (op == Load) return load();
        if (op != Run || !q->id) return EINVAL;
        auto *g = graph(q->id);
        if (!g) return EINVAL;
        uint64_t t = now();
        if (q->value <= t) return EAGAIN;
        if (q->value - t > 30 * second) return EINVAL;
        r.stats.queue_us = (t - arrived) / 1000;
        watchdog = q->value + second;
        ++started;
        int e = device.run(*g, q->value, r.stats);
        if (e) ++errors;
        ++finished;
#if !OPD_NPU_SIMULATOR
        if (device.active) dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
                                          worker, nullptr, maintenanceTick);
#endif
        watchdog = 0;
        return e;
    }
};

bool valid(Request &q, bool opening) {
    auto &h = q.head;
    if (h.msgh_bits & MACH_MSGH_BITS_COMPLEX || h.msgh_size < sizeof(Request) ||
        MACH_MSGH_BITS_REMOTE(h.msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE ||
        !MACH_PORT_VALID(h.msgh_remote_port) || q.abi != OPD_NPU_CLIENT_ABI) return false;
    if (opening ? (h.msgh_id != Open && h.msgh_id != Info) : h.msgh_id == Open) return false;
    return h.msgh_id == Load || h.msgh_size == sizeof(Request);
}

bool reply(Request &q, Response &r) {
    r.head.msgh_id = q.head.msgh_id;
    r.head.msgh_remote_port = q.head.msgh_remote_port;
    r.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    if (r.port.name) {
        r.head.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
        r.body.msgh_descriptor_count = 1;
        r.port.type = MACH_MSG_PORT_DESCRIPTOR;
        r.port.disposition = q.head.msgh_id == Open ? MACH_MSG_TYPE_MAKE_SEND : MACH_MSG_TYPE_MOVE_SEND;
    }
    auto kr = mach_msg(&r.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(r), 0, 0, 0, 0);
    if (kr) {
        mach_port_deallocate(mach_task_self(), q.head.msgh_remote_port);
        if (r.port.name && q.head.msgh_id != Open) mach_port_deallocate(mach_task_self(), r.port.name);
    }
    return kr == KERN_SUCCESS;
}

void serve(void *context) {
    std::unique_ptr<Session> s(static_cast<Session *>(context));
    constexpr size_t limit = sizeof(Request) + maxPlan + sizeof(mach_msg_max_trailer_t);
    std::unique_ptr<uint8_t[]> bytes(new uint8_t[limit]);
    Request &q = *reinterpret_cast<Request *>(bytes.get());
    s->q = &q;
    for (;;) {
        auto kr = mach_msg(&q.head, MACH_RCV_MSG, 0, limit, s->port, 0, 0);
        if (kr == MACH_RCV_TOO_LARGE || kr == MACH_RCV_INTERRUPTED) continue;
        if (kr) break;
        if (q.head.msgh_id == MACH_NOTIFY_NO_SENDERS) { mach_msg_destroy(&q.head); break; }
        if (!valid(q, false)) { mach_msg_destroy(&q.head); continue; }
        s->arrived = now();
        s->r = {};
        const bool run = q.head.msgh_id == Run;
        if (run && q.value <= s->arrived) s->r.error = EAGAIN;
        else if (run && q.value - s->arrived > 30 * second) s->r.error = EINVAL;
        else if (run && dispatch_semaphore_wait(runSlot, dispatch_time(DISPATCH_TIME_NOW, q.value - s->arrived)))
            s->r.error = EAGAIN;
        else {
            dispatch_sync_f(worker, s.get(), [](void *p) {
                auto &c = *static_cast<Session *>(p);
                c.r.error = c.handle();
            });
            if (run) dispatch_semaphore_signal(runSlot);
        }
        if (!reply(q, s->r)) break;
    }
    mach_port_mod_refs(mach_task_self(), s->port, MACH_PORT_RIGHT_RECEIVE, -1);
    dispatch_sync_f(worker, s.get(), [](void *p) {
        auto &c = *static_cast<Session *>(p);
        for (auto &g : c.graphs) if (g.id) c.unload(g);
        for (auto &r : c.regions) if (r.id) c.release(r);
    });
    --clients;
}

void accept(Request &q) {
    Response r{};
    if (q.head.msgh_id == Info) {
        Counters c{clients, regionCount, graphCount, usedBytes, started, finished, errors};
        static_assert(sizeof(c) <= sizeof(r.info));
        memcpy(&r.info, &c, sizeof(c));
        reply(q, r);
        return;
    }
    if (clients >= maxClients) { r.error = EAGAIN; reply(q, r); return; }
    auto s = std::make_unique<Session>();
    mach_port_t previous = 0;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &s->port) ||
        mach_port_request_notification(mach_task_self(), s->port, MACH_NOTIFY_NO_SENDERS, 1,
                                       s->port, MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous)) {
        if (s->port) mach_port_mod_refs(mach_task_self(), s->port, MACH_PORT_RIGHT_RECEIVE, -1);
        r.error = ENOMEM;
        reply(q, r);
        return;
    }
    r.port.name = s->port;
    if (!reply(q, r)) {
        mach_port_mod_refs(mach_task_self(), s->port, MACH_PORT_RIGHT_RECEIVE, -1);
        return;
    }
    ++clients;
    // Queue this before the first session message, independently of how
    // quickly the send right is relinquished. Open itself stays bounded.
    dispatch_async_f(worker, nullptr, opened);
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), s.release(), serve);
}

int listen() {
    mach_port_t port = 0;
    name_t name{};
    if (strlcpy(name, serviceName(), sizeof(name)) >= sizeof(name)) return 64;
#if OPD_NPU_SIMULATOR
    if (!strcmp(name, OPD_NPU_CLIENT_SERVICE)) return 64;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) ||
        mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) ||
        bootstrap_register(bootstrap_port, name, port)) {
        fprintf(stderr, "cannot register simulator service %s\n", name);
        return 1;
    }
#pragma clang diagnostic pop
#else
    if (bootstrap_check_in(bootstrap_port, name, &port)) return 1;
#endif
    runSlot = dispatch_semaphore_create(1);
    worker = dispatch_queue_create("org.opd2515.npud.worker",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
    auto maintenance = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, worker);
    dispatch_source_set_timer(maintenance, DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC, 5 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler_f(maintenance, maintenanceTick);
    dispatch_resume(maintenance);
    fprintf(stderr, "opd-npud ready: %s\n", name);
    uint64_t last = now();
    for (;;) {
        struct { Request q; mach_msg_max_trailer_t trailer; } buf{};
        auto kr = mach_msg(&buf.q.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(buf), port, 50, 0);
        if (kr == KERN_SUCCESS) {
            if (valid(buf.q, true)) accept(buf.q);
            else mach_msg_destroy(&buf.q.head);
        } else if (kr != MACH_RCV_TIMED_OUT && kr != MACH_RCV_TOO_LARGE && kr != MACH_RCV_INTERRUPTED) {
            return 1;
        }
        uint64_t t = now(), limit = watchdog;
        if (limit && t >= limit) { fprintf(stderr, "job watchdog expired\n"); _exit(1); }
        if (clients) last = t;
        if (t - last >= 120 * second) break;
    }
    dispatch_sync_f(worker, nullptr, [](void *) { device.stop(); });
#if !OPD_NPU_SIMULATOR
    dispatch_group_wait(device.closing.group, DISPATCH_TIME_FOREVER); // outside worker, on process exit only
#endif
    return 0;
}
} // namespace
} // namespace npud
int main(int argc, char **argv) {
#if OPD_NPU_SIMULATOR
    if (argc != 2 || strcmp(argv[1], "--simulate")) return 64;
#else
    (void)argv;
    if (argc != 1 || geteuid()) return 64;
#endif
    return npud::listen();
}
