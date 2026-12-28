// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included in namespace x1e_ane after the MIL plan definitions.
//
// No raw physical buffers or device selectors cross this boundary. We use a
// single regular opd-npud client and serialize load/run/unload so an incoming
// request can never change a live graph's constants.
struct RawOutputLayout {
    size_t width = 0, rows = 0, bytes = 0;
};

struct BridgeState {
    std::mutex mu;
    opd_npu_client *client = nullptr;
    opd_npu_client_info info{};
    opd_npu_region arena{};
    std::weak_ptr<CompiledModelPlan> owner;
    uint32_t graph = 0;
    int proc = -1;

    void close() {
        if (client) opd_npu_client_close(client);
        client = nullptr;
        arena = {};
        graph = 0;
        owner.reset();
    }
    ~BridgeState() { close(); }

    using Clock = std::chrono::steady_clock;
    bool ensure_dsp(Clock::time_point until = {}) {
        unsigned opens = 0;
        for (;;) {
            int rc = 0;
            if (!client) {
                ++opens;
                rc = opd_npu_client_open(&client);
            }
            if (!rc) rc = opd_npu_client_get_info(client, &info);
            bool compatible = !rc && info.abi == OPD_NPU_CLIENT_ABI;
#if !OPD_NPU_SIMULATOR
            compatible = compatible && !info.simulated;
#endif
            if (compatible && info.state == OPD_NPU_READY && info.module_abi == OPD_NPU_ABI_VERSION)
                return true;
            // launchd may exceed Open's 49 ms deadline. Retry the handshake
            // only a few times; once connected, poll only the STARTING state.
            bool opening = !client && rc == EAGAIN && opens < 3;
            if ((opening || (compatible && info.state == OPD_NPU_STARTING)) && Clock::now() < until) {
                usleep(100000);
                continue;
            }
            fprintf(stderr, "OPD_ANE unavailable rc=%d state=%u abi=%#x sim=%u\n",
                    rc, info.state, info.module_abi, info.simulated);
            if (rc == EPIPE || rc == ETIMEDOUT || info.state == OPD_NPU_FAILED) close();
            return false;
        }
    }
    void unload() {
        if (graph) opd_npu_client_unload(client, graph);
        graph = 0;
        owner.reset();
    }
    void release_plan_bufs(CompiledModelPlan &p) {
        if (owner.lock().get() == &p) close();
    }
};

static BridgeState &g_state() {
    // Program registries may release their last entry during static teardown.
    static BridgeState *state = new BridgeState;
    return *state;
}

// The client accepts a sealed graph rather than the X Elite loader's mutable
// PREPACK RPC. Materialize any constant GEMM B tiles before the first Load.
static bool bind_weights(const CompiledModelPlan &p, uint8_t *dst, size_t n) {
    if (p.host_wt_init.size() > n) return false;
    if (!p.host_wt_init.empty()) memcpy(dst, p.host_wt_init.data(), p.host_wt_init.size());
    for (const auto &job : p.prepacks) {
        size_t rows = (size_t(job.K) + 31) / 32;
        size_t cols = (size_t(job.N) + 31) / 32;
        if (!rows || !cols || job.packed_off % 2 || job.raw_off % 2 ||
            job.packed_off > n || rows * cols > (n - job.packed_off) / 2048 ||
            job.raw_off > p.host_wt_init.size() ||
            size_t(job.N) * job.K > (p.host_wt_init.size() - job.raw_off) / 2) return false;
        const auto *src = reinterpret_cast<const uint16_t *>(p.host_wt_init.data() + job.raw_off);
        auto *out = reinterpret_cast<uint16_t *>(dst + job.packed_off);
        memset(out, 0, rows * cols * 2048);
        for (size_t k = 0; k < job.K; ++k) {
            for (size_t j = 0; j < job.N; ++j) {
                size_t tile = (j / 32) * rows + k / 32;
                size_t lane = ((k % 32) / 2) * 64 + (j % 32) * 2 + (k & 1);
                out[tile * 1024 + lane] = src[job.transB ? j * job.K + k : k * job.N + j];
            }
        }
    }
    return true;
}

// OPD plans describe the exact compact extent. Use the same row convention
// as Espresso CPU for the *external* ANE transport, not for the staging span.
struct SurfaceLayout {
    size_t rows, rowBytes, pitch;

    bool resolve(uint32_t sid, const RuntimeTensorDesc &td) {
        size_t cap = 0;
        if (!td.elms || td.byte_off || !dsp_query_iosurface_size(sid, cap) || cap < td.byte_size) return false;
        bool bgra = td.dtype == "pixel_buffer_bgra8";
        if (bgra) {
            if (td.shape.size() != 2) return false;
            rows = td.shape[0];
            rowBytes = size_t(td.shape[1]) * 4;
        } else {
            size_t w = td.shape.size() < 2 ? td.elms : td.shape.back();
            if (!w || td.elms % w || td.byte_size != size_t(td.elms) * 2) return false;
            rows = td.elms / w;
            rowBytes = w * 2;
        }
        if (!rows || !rowBytes || rows * rowBytes != td.byte_size) return false;
        pitch = (rowBytes + 63) & ~size_t(63);
        if (rows == 1 || pitch > cap / rows) pitch = rowBytes;
        return true;
    }

    bool copy(uint32_t sid, uint8_t *compact, bool output) const {
        std::vector<uint8_t> tmp;
        if (pitch != rowBytes) tmp.resize(rows * pitch);
        uint8_t *raw = tmp.empty() ? compact : tmp.data();
        size_t cap;
        if (!output && !AneSurfaceScope::current->transfer(sid, OpdAneRead, raw, rows * pitch, cap)) return false;
        if (!tmp.empty()) for (size_t i = 0; i < rows; ++i) {
            auto *physical = raw + i * pitch;
            auto *logical = compact + i * rowBytes;
            if (output) memcpy(physical, logical, rowBytes);
            else memcpy(logical, physical, rowBytes);
        }
        return !output || dsp_write_iosurface_bytes(sid, raw, rows * pitch);
    }
};

static bool run_plan_with_surface_ids(std::shared_ptr<CompiledModelPlan> &plan,
                                      const uint32_t *inputs, size_t nin,
                                      const uint32_t *outputs, size_t nout,
                                      uint64_t *copied, const char **err,
                                      int proc_idx = -1, RawOutputLayout *layouts = nullptr) {
    if (copied) *copied = 0;
    if (err) *err = nullptr;
    auto &st = g_state();
    std::lock_guard<std::mutex> guard(st.mu);
    auto fail = [&](const char *why, int rc = 0) {
        if (err) *err = why;
        fprintf(stderr, "OPD_ANE rejected model=%s proc=%d stage=%s rc=%d\n",
                plan ? plan->label.c_str() : "-", proc_idx, why, rc);
        if (rc == EPIPE || rc == ETIMEDOUT) st.close();
        return false;
    };
    if (!plan || !plan->supported || !AneSurfaceScope::current || !inputs || !outputs ||
        !nin || !nout || nin > 13 || nout > 13 - nin) return fail("arguments");
    if (!plan->procs.empty() && size_t(proc_idx) >= plan->procs.size()) return fail("procedure");
    SubProc *sp = plan->procs.empty() ? nullptr : &plan->procs[proc_idx];
    auto &status = sp ? sp->execution : plan->execution;
    if (status.terminal) return fail("retired-graph", status.terminal);
    const auto &program = sp ? sp->exec_plan : plan->exec_plan;
    const auto &in = sp ? sp->inputs : plan->inputs;
    const auto &out = sp ? sp->outputs : plan->outputs;
    if (nin != in.size() || nout != out.size() || program.empty()) return fail("interface");

    // Match the compiler's ext_idx order: constants, writable scratch, inputs,
    // outputs. The daemon (not this process) remaps scratch for FastRPC.
    opd_npu_span spans[15]{};
    SurfaceLayout physical[13]{};
    size_t bytes = 0;
    auto add = [&](size_t i, uint32_t size, uint32_t use) {
        spans[i] = {0, uint32_t(bytes), size, use};
        bytes += (size_t(size) + 127) & ~size_t(127);
    };
    add(0, plan->total_wt_bytes, OPD_NPU_SPAN_CONST);
    add(1, sp ? sp->total_ext_scratch_bytes : plan->total_ext_scratch_bytes, OPD_NPU_SPAN_SCRATCH);
    for (size_t i = 0; i < nin + nout; ++i) {
        const auto &td = i < nin ? in[i] : out[i - nin];
        if (!physical[i].resolve(i < nin ? inputs[i] : outputs[i - nin], td)) return fail("surface-layout");
        add(i + 2, td.byte_size, i < nin ? OPD_NPU_SPAN_IN : OPD_NPU_SPAN_OUT);
    }
    if (!st.ensure_dsp()) return fail("unavailable");
    if (!st.graph || st.owner.lock() != plan || st.proc != proc_idx) {
        st.unload();
        // Direct DMA pages exported by npud cannot be reused by another
        // client. Reuse one mapping across alternating OCR models instead
        // of retiring an entire set of pages for each crop width.
        if (bytes > st.arena.bytes) {
            if (st.arena.id) opd_npu_client_free(st.client, &st.arena);
            if (bytes > UINT32_MAX) return fail("arena-size");
            int rc = opd_npu_client_alloc(st.client, bytes, &st.arena);
            // If the previous process retired the last available DMA pages,
            // Alloc starts a fresh User PD and returns EAGAIN without mapping
            // anything. Retry exactly this allocation once after READY, never
            // a graph, and do not wait on a power pause or failed session.
            if (rc == EAGAIN && st.ensure_dsp(BridgeState::Clock::now() + std::chrono::seconds(10))) {
                fprintf(stderr, "OPD_ANE retry stage=arena bytes=%zu\n", bytes);
                rc = opd_npu_client_alloc(st.client, bytes, &st.arena);
            }
            if (rc) return fail("arena", rc);
        }
        if (!bind_weights(*plan, static_cast<uint8_t *>(st.arena.ptr), spans[0].bytes)) return fail("weights");
        for (size_t i = 0; i < nin + nout + 2; ++i) spans[i].region = st.arena.id;
        int rc = opd_npu_client_load(st.client, program.data(), program.size(), spans, nin + 2, nout, &st.graph);
        if (rc) { status.record(rc); return fail("load", rc); }
        st.owner = plan;
        st.proc = proc_idx;
    }
    auto *base = static_cast<uint8_t *>(st.arena.ptr);
    for (size_t i = 0; i < nin; ++i) {
        if (!physical[i].copy(inputs[i], base + spans[2 + i].offset, false)) return fail("read");
        if (copied) *copied += physical[i].pitch * physical[i].rows;
    }
    // Test-only correlation with a fresh synthetic image. Inspect the actual
    // compact detector input before the DSP consumes it; never log pixels.
    static const auto testBase = opd_card::testBase();
    unsigned card = 0;
    if (testBase && plan->label == "cr_td" && nin == 1 && in[0].dtype == "pixel_buffer_bgra8" &&
        physical[0].rows == 480 && physical[0].rowBytes == 480 * 4)
        card = opd_card::match(base + spans[2].offset, testBase);
    opd_npu_run_stats stats{};
    int rc = opd_npu_client_run(st.client, st.graph, st.info.simulated ? 30000 : 2500, &stats);
    if (rc) { status.record(rc); return fail("run", rc); }
    for (size_t j = 0; j < nout; ++j) {
        auto *data = base + spans[2 + nin + j].offset;
        const auto *half = reinterpret_cast<const uint16_t *>(data);
        for (size_t i = 0; i < out[j].elms; ++i) {
            if ((half[i] & 0x7c00) == 0x7c00) return fail("nonfinite");
        }
    }
    for (size_t j = 0; j < nout; ++j) {
        const auto &layout = physical[nin + j];
        if (!layout.copy(outputs[j], base + spans[2 + nin + j].offset, true)) return fail("write");
        if (layouts) layouts[j] = {layout.rowBytes / 2, layout.rows, layout.pitch * layout.rows};
        if (copied) *copied += layout.pitch * layout.rows;
    }
    fprintf(stderr, "OPD_ANE done request=%llu model=%s proc=%d graph=%u sim=%u backend=%u dsp_us=%u total_us=%u card=%u\n",
            AneSurfaceScope::current->request_id(), plan->label.c_str(), proc_idx, st.graph, st.info.simulated,
            stats.backend, stats.dsp_us, stats.total_us, card);
    return true;
}
