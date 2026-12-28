// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build the standalone client in this TU so diagnostics can query the same
// Mach service directly, even while its serial DSP queue is busy.
#include "client/Diagnostics.h"
#include "dsp/opd_npu_ops.h"
#include <atomic>
#include <cstdio>
#include <thread>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>

namespace {
using npud::Counters;

struct Client {
    opd_npu_client *c = nullptr;
    ~Client() { opd_npu_client_close(c); }
    int open() {
        int e = EAGAIN;
        // Each try waits 50 ms. The system checks a binary it has never seen
        // before its first launch, which can take more than a second.
        for (unsigned attempt = 0; e == EAGAIN && attempt < 160; ++attempt) {
            if (attempt) usleep(10000);
            e = opd_npu_client_open(&c);
        }
        if (e) return e;
        for (int i = 0; i < 600; ++i) {
            opd_npu_client_info info{};
            if ((e = opd_npu_client_get_info(c, &info))) return e;
            if (info.state == OPD_NPU_READY) return 0;
            if (info.state == OPD_NPU_FAILED) return EPIPE;
            if (info.state == OPD_NPU_PAUSED) return EAGAIN;
            usleep(50000);
        }
        return EAGAIN;
    }

    int job(bool large) {
        constexpr unsigned count = 128;
        const uint32_t bytes = large ? 512 * 1024 : 128;
        opd_npu_region m{};
        int e = opd_npu_client_alloc(c, 3 * bytes, &m);
        if (e) return e;
        auto *data = static_cast<uint16_t *>(m.ptr);
        for (unsigned i = 0; i < bytes / 2; ++i) data[i] = i & 1 ? 0xbc00 : 0x3c00;
        struct {
            x1e_npu_graph_hdr_t h;
            x1e_npu_graph_tensor_t tensors[3];
            x1e_npu_graph_op_t ops[count];
        } plan{};
        plan.h = {X1E_NPU_GRAPH_MAGIC, 1, 3, count, 0, OPD_NPU_GRAPH_FORCE_HVX, {}};
        for (unsigned i = 0; i < 3; ++i)
            plan.tensors[i] = {0, 0, i + 1, 0, bytes, {1, 1, 1, bytes / 2}};
        for (unsigned i = 0; i < count; ++i) {
            auto &op = plan.ops[i];
            op.opcode = X1E_NPU_GOP_UNARY_ACT;
            op.act = X1E_NPU_ACT_RELU;
            op.n_inputs = 1;
            op.in[0] = i ? 2 - (i & 1) : 0;
            op.out = 1 + (i & 1);
        }
        opd_npu_span spans[] = {{m.id, 0, bytes, OPD_NPU_SPAN_IN},
                                {m.id, bytes, bytes, OPD_NPU_SPAN_SCRATCH},
                                {m.id, 2 * bytes, bytes, OPD_NPU_SPAN_OUT}};
        uint32_t graph;
        e = opd_npu_client_load(c, &plan, sizeof(plan), spans, 2, 1, &graph);
        if (!e) e = opd_npu_client_run(c, graph, 10000, nullptr);
        if (e) return e;
        for (unsigned i = 0; i < bytes / 2; ++i)
            if (data[bytes + i] != (i & 1 ? 0 : 0x3c00)) return EIO;
        return 0; // close with live handles; the server must reclaim both
    }
};

bool reclaimed(const Counters &base, unsigned jobs, Counters &out) {
    for (unsigned i = 0; i < 1000; ++i) {
        if (!counters(out)) return false;
        if (out.sessions == base.sessions && out.graphs == base.graphs && out.regions == base.regions &&
            out.bytes == base.bytes && out.started == base.started + jobs &&
            out.finished == base.finished + jobs && out.errors == base.errors) return true;
        usleep(10000);
    }
    return false;
}

int check(bool ok, const char *name) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    return ok ? 0 : 1;
}
} // namespace

int opd_npu_stress() {
    // Fork before starting libdispatch or opening any connection. The parent
    // starts the victim only when no other graph is outstanding.
    int gate[2];
    if (pipe(gate)) return check(false, "victim pipe");
    pid_t pid = fork();
    if (pid < 0) return check(false, "victim fork");
    if (!pid) {
        close(gate[1]);
        char go;
        if (read(gate[0], &go, 1) != 1) _exit(1);
        Client victim;
        _exit(victim.open() || victim.job(true) ? 1 : 0);
    }
    close(gate[0]);
    Client anchor;
    Counters before{}, after{};
    int rc = anchor.open();
    // NO_SENDERS is asynchronous. Start with the anchor as the only client,
    // never with a baseline that still includes a previous process's pages.
    bool ok = false;
    for (int i = 0; !rc && i < 200 && counters(before); ++i) {
        if (before.sessions == 1 && !before.regions && !before.graphs && !before.bytes &&
            before.started == before.finished) { ok = true; break; }
        usleep(10000);
    }
    for (int i = 0; i < 50 && ok; ++i) {
        Client client;
        rc = client.open();
        ok = !rc;
    }
    ok = ok && reclaimed(before, 0, after);
    if (!ok) {
        fprintf(stderr, "FAIL 50 sessions: rc=%d clients=%u->%u regions=%u->%u jobs=%u->%u\n",
                rc, before.sessions, after.sessions, before.regions, after.regions,
                before.finished, after.finished);
        close(gate[1]);
        waitpid(pid, nullptr, 0);
        return 1;
    }
    check(true, "50 open/close sessions, counters restored");
    bool running = false;
    if (write(gate[1], "x", 1) == 1) {
        uint64_t until = now() + 5 * NSEC_PER_SEC;
        while (now() < until && counters(after)) {
            if (after.started > before.started) {
                running = after.started > after.finished;
                break;
            }
            usleep(250);
        }
    }
    close(gate[1]);
    int status = 0;
    bool killed = !kill(pid, SIGKILL);
    bool reaped = waitpid(pid, &status, 0) == pid;
    ok = running && killed && reaped && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL &&
         reclaimed(before, 1, after);
    if (check(ok, "SIGKILL while graph in flight, no orphan allocations")) return 1;

    std::atomic<unsigned> ready{0};
    auto job = [&] (int &result) {
        Client c;
        result = c.open();
        ++ready;
        while (ready < 2) std::this_thread::yield();
        if (!result) result = c.job(false);
    };
    int a = 0, b = 0;
    std::thread t(job, std::ref(a));
    job(b);
    t.join();
    if (check(!a && !b, "two simultaneous clients, exact FP16 outputs")) return 1;
    ok = reclaimed(before, 3, after);
    printf("%s sessions=%u->%u regions=%u->%u graphs=%u->%u bytes=%u->%u jobs=%u->%u errors=%u->%u\n",
           ok ? "PASS" : "FAIL", before.sessions, after.sessions, before.regions, after.regions,
           before.graphs, after.graphs, before.bytes, after.bytes, before.finished, after.finished,
           before.errors, after.errors);
    return ok ? 0 : 1;
}
