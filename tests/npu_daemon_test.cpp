// SPDX-License-Identifier: BSD-2-Clause-Patent
// Include the private wire once to observe the server's actual in-flight
// counter. Never infer queue order from a sleep on the sending thread.
#include "client/opd_npu_client.cpp"
#include "daemon/Counters.h"
#include "daemon/Retirement.h"
#include "daemon/Policy.h"
#include "dsp/opd_npu_ops.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <unistd.h>
#include <sys/wait.h>

struct Wire {
    x1e_npu_graph_hdr_t h{0x58314752, 1, 4, 2, 0, 0, {}};
    x1e_npu_graph_tensor_t t[4]{};
    x1e_npu_graph_op_t op[2]{};
    Wire() {
        for (unsigned i = 0; i < 4; ++i) t[i] = {0, 0, i + 1, 0, 128, {1, 1, 1, 64}};
        op[0].opcode = 5;
        op[0].n_inputs = 2;
        op[0].in[1] = 1;
        op[0].out = 2;
        op[1].opcode = 6;
        op[1].act = 1;
        op[1].n_inputs = 1;
        op[1].in[0] = 2;
        op[1].out = 3;
    }
};

// A cold process under TSan can spend the 49 ms handshake budget starting
// libdispatch threads. Respect the public EAGAIN contract without retrying
// invalid sessions or transport errors.
static int connectClient(opd_npu_client **c) {
    for (int attempt = 0; attempt < 10; ++attempt) {
        int e = opd_npu_client_open(c);
        if (e != EAGAIN) return e;
        usleep(10000);
    }
    return EAGAIN;
}

static void testColdStart(bool paused) {
    const auto start = now();
    unsigned attempts = 0;
    bool observed = false;
    while (now() - start < 2 * NSEC_PER_SEC) {
        opd_npu_client *c = nullptr;
        const int e = opd_npu_client_open(&c);
        assert(!e || e == EAGAIN);
        if (!e) {
            ++attempts;
            opd_npu_client_info info{};
            assert(!opd_npu_client_get_info(c, &info));
            opd_npu_client_close(c); // never keep a handle across a tick
            if (info.state == OPD_NPU_READY) {
                assert(observed && attempts > 1 && info.simulated);
                assert(info.module_abi == OPD_NPU_ABI_VERSION);
                const auto elapsed = now() - start;
                assert(elapsed >= NSEC_PER_SEC && elapsed < 2 * NSEC_PER_SEC);
                printf("PASS %s open/info/close every 1 ms: READY in %llu ms (%u opens)\n",
                       paused ? "paused" : "cold", (unsigned long long)(elapsed / NSEC_PER_MSEC), attempts);
                return;
            }
            assert(info.state == (paused ? OPD_NPU_PAUSED : OPD_NPU_STARTING));
            observed = true;
        }
        usleep(1000);
    }
    assert(false && "short-lived clients must start a cold backend within two seconds");
}

static void testRetirement() {
    npud::Retirement retired{};
    for (uint32_t i = 0; i < 448; ++i) {
        retired.retire(4096, i);
        assert(!retired.due(0, i + 1));
    }
    assert(retired.bytes == 448 * 4096);
    assert(!retired.due(0, 30000000446ULL) && retired.due(0, 30000000447ULL));
    retired.pressure = true;
    assert(!retired.due(4096, 448) && retired.due(0, 448));

    auto queue = dispatch_queue_create("npud.test.owner", DISPATCH_QUEUE_SERIAL);
    auto release = dispatch_semaphore_create(0);
    auto responsive = dispatch_semaphore_create(0);
    auto done = dispatch_semaphore_create(0);
    npud::PdClose state;
    auto *close = &state;
    dispatch_sync(queue, ^{
        close->begin(queue, ^{
            dispatch_semaphore_wait(release, DISPATCH_TIME_FOREVER);
        }, ^{
            assert(!close->pending);
            dispatch_semaphore_signal(done);
        });
    });
    dispatch_async(queue, ^{
        assert(close->pending);
        dispatch_semaphore_signal(responsive);
    });
    assert(!dispatch_semaphore_wait(responsive, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
    dispatch_semaphore_signal(release);
    assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
    dispatch_group_wait(state.group, DISPATCH_TIME_FOREVER);
    dispatch_release(state.group);
    dispatch_release(done);
    dispatch_release(responsive);
    dispatch_release(release);
    dispatch_release(queue);
    puts("PASS 448 frees without recycle; pressure and idle recycle only with zero live pages; serial owner responds during RELEASE");
}

static void waitForJob() {
    mach_port_t port = 0;
    assert(!bootstrap_look_up(bootstrap_port, serviceName(), &port));
    const uint64_t end = now() + 500 * NSEC_PER_MSEC;
    for (;;) {
        Request q{};
        Response r{};
        assert(!exchange(port, Info, q, sizeof(q), r, end));
        npud::Counters counts{};
        memcpy(&counts, &r.info, sizeof(counts));
        if (counts.started != counts.finished) break;
        assert(now() < end);
        usleep(1000);
    }
    mach_port_deallocate(mach_task_self(), port);
}

static void exercise(int die = 0, bool malformed = false) {
    opd_npu_client *c;
    int e = connectClient(&c);
    if (e) fprintf(stderr, "open error %d\n", e);
    assert(!e);
    if (die == 1) _exit(0);
    opd_npu_client_info info{};
    assert(!opd_npu_client_get_info(c, &info) && info.simulated && info.state == OPD_NPU_READY);
    assert(info.module_abi == OPD_NPU_ABI_VERSION);
    if (die == 2) _exit(0);
    opd_npu_region a{};
    assert(!opd_npu_client_alloc(c, 512, &a));
    if (die == 3) _exit(0);
    auto *p = static_cast<uint16_t *>(a.ptr);
    for (unsigned i = 0; i < 256; ++i) assert(p[i] == 0);
    for (unsigned i = 0; i < 64; ++i) {
        p[i] = i & 1 ? 0xc200 : 0x3c00; // -3 or 1
        p[i + 64] = 0x4000; // 2
    }
    Wire w;
    opd_npu_span s[] = {{a.id, 0, 128, 1}, {a.id, 128, 128, 4}, {a.id, 256, 128, 8}, {a.id, 384, 128, 2}};
    uint32_t g;
    auto load = [&] { return opd_npu_client_load(c, &w, sizeof(w), s, 3, 1, &g); };
    if (malformed) {
        w.h.n_ops = UINT32_MAX; assert(load() == ENOTSUP); w = {};
        w.t[0].byte_offset = UINT32_MAX; assert(load() == ENOTSUP); w = {};
        w.op[1].out = 0; assert(load() == ENOTSUP); w = {};
        w.t[1].ext_idx = 5; assert(load() == ENOTSUP); w = {};
        s[3].offset = 0; assert(load() == ENOTSUP); s[3].offset = 384;
        s[0].region++; assert(load() == EINVAL); s[0].region--;
        s[0].bytes = 513; assert(load() == EINVAL); s[0].bytes = 128;
    }
    assert(!load());
    if (die == 4) _exit(0);
    if (die == 9) {
        opd_npu_client *peer;
        assert(!connectClient(&peer));
        opd_npu_region other{};
        assert(!opd_npu_client_alloc(peer, 512, &other));
        for (auto &span : s) span.region = other.id;
        uint32_t graph = 0;
        assert(!opd_npu_client_load(peer, &w, sizeof(w), s, 3, 1, &graph));
        std::thread first([&] { assert(!opd_npu_client_run(peer, graph, 2000, nullptr)); });
        waitForJob();
        assert(opd_npu_client_run(peer, graph, 20, nullptr) == EAGAIN);
        assert(opd_npu_client_run(c, g, 20, nullptr) == EAGAIN);
        first.join();
        assert(!opd_npu_client_get_info(c, &info) && info.state == OPD_NPU_READY);
        assert(!opd_npu_client_run(c, g, 2000, nullptr));
        opd_npu_client_close(peer);
        opd_npu_client_close(c);
        puts("PASS queued deadline is EAGAIN; same session and graph succeed on retry");
        return;
    }
    if (malformed) {
        Wire full;
        full.t[2].ext_idx = 14;
        full.t[3].ext_idx = 15;
        opd_npu_span many[15]{};
        for (int i = 0; i < 13; ++i) many[i] = s[i == 1];
        many[13] = s[2];
        many[14] = s[3];
        uint32_t graph;
        assert(!opd_npu_client_load(c, &full, sizeof(full), many, 14, 1, &graph));
        opd_npu_run_stats detail{};
        assert(!opd_npu_client_run(c, graph, 2000, &detail));
        assert(detail.backend == OPD_NPU_BACKEND_SCALAR);
        opd_npu_client_unload(c, graph);
        puts("PASS full 15-span graph plus private one-call statistics");
    }
    w.h.magic = 0; // the loaded graph must not follow client mutations
    opd_npu_run_stats stats{};
    if (die == 10) {
        for (unsigned i = 1; i <= 8; ++i) {
            const int wanted = i >= 2 && i <= 4 ? EAGAIN : 0;
            assert(opd_npu_client_run(c, g, 2000, &stats) == wanted);
            if (!wanted) assert(stats.backend == OPD_NPU_BACKEND_SCALAR);
        }
        opd_npu_client_close(c);
        puts("PASS retry3: EAGAIN only on RUN 2, 3, 4");
        return;
    }
    if (die == 8) {
        assert(opd_npu_client_run(c, g, 20, &stats) == ETIMEDOUT);
        assert(opd_npu_client_get_info(c, &info) == EPIPE);
        opd_npu_client_close(c);
        puts("PASS deadline invalidates the timed-out session");
        return;
    }
    e = opd_npu_client_run(c, g, 2000, &stats);
    if (e) fprintf(stderr, "run error %d\n", e);
    assert(!e);
    for (unsigned i = 0; i < 64; ++i) assert(p[192 + i] == (i & 1 ? 0 : 0x4200));
    if (die == 5) _exit(0);
    opd_npu_client_unload(c, g);
    if (die == 6) _exit(0);
    assert(opd_npu_client_run(c, g, 1000, nullptr) == EINVAL);
    opd_npu_client_free(c, &a);
    if (die == 7) _exit(0);
    opd_npu_client_close(c);
}

int main(int argc, char **argv) {
    if (argc == 2 && (!strcmp(argv[1], "cold") || !strcmp(argv[1], "paused1s"))) {
        testColdStart(!strcmp(argv[1], "paused1s"));
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "touch")) {
        opd_npu_client *c = nullptr;
        assert(!connectClient(&c));
        opd_npu_client_close(c); // a single Open, no Info, no work and no retained client
        return 0;
    }
    if (argc == 2) { exercise(atoi(argv[1])); return 0; }
    Opd2515CoreTelemetryV1 t{};
    assert(!npud::permitted(t, false, 0));
    t.abiVersion = 1;
    t.structSize = sizeof(t);
    t.flags = OPD_TELEM_FLAG_BATTERY | OPD_TELEM_FLAG_TSENS;
    t.batValid = t.tsensValidCount = 1;
    t.socPct = 15;
    t.tsensDeciC[0] = t.tsensMaxDeciC = 899;
    assert(npud::permitted(t, false, 0) && !npud::permitted(t, true, 0));
    t.tsensMaxDeciC = 900;
    assert(!npud::permitted(t, false, 0));
    t.socPct = 14;
    t.tsensMaxDeciC = 400;
    assert(!npud::permitted(t, false, 0));
    testRetirement();
    exercise(0, true);
    opd_npu_client *a = nullptr, *b = nullptr;
    assert(!connectClient(&a) && !connectClient(&b));
    opd_npu_region pages[64]{}, other{}, over{};
    for (auto &page : pages) assert(!opd_npu_client_alloc(a, 512, &page));
    assert(opd_npu_client_alloc(a, 1, &over) == ENOMEM);
    assert(!opd_npu_client_alloc(b, 512, &other));
    memset(pages[0].ptr, 0x55, 512);
    assert(pages[0].id == other.id && !*static_cast<uint8_t *>(other.ptr));
    opd_npu_client_close(a);
    opd_npu_client_close(b);
    puts("PASS region quota and separate pages for equal IDs in different sessions");
    puts("PASS graph, scratch, private plan and malformed descriptors");
    for (int step = 1; step <= 7; ++step) {
        char arg[] = {char('0' + step), 0};
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) { execl(argv[0], argv[0], arg, nullptr); _exit(127); }
        int status;
        assert(waitpid(pid, &status, 0) == pid && status == 0);
    }
    std::vector<std::thread> batch;
    for (unsigned i = 0; i < 16; ++i) batch.emplace_back([] { exercise(); });
    for (auto &t : batch) t.join();
    puts("PASS client deaths at seven steps and 16 concurrent sessions");
}
