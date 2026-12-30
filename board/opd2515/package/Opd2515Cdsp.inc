// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included inside Opd2515Rproc.cpp. Its single worker owns the GLINK edge,
// firmware handles and proxy votes; no second IRQ, thread or power voter.
IOLock *gCdspGate;
uint32_t gCdspWakeTicket;

// No CDSP register reads, votes, PAS init, SMEM allocations or doorbells here.
// The worker serializes this with the other subsystem commands.
bool cdspMemoryAvailable() {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *data = chosen ? OSDynamicCast(OSData, chosen->getProperty("darwinboot-memory-outside-kept")) : nullptr;
    const void *pairs = data ? data->getBytesNoCopy() : nullptr;
    const size_t bytes = data ? data->getLength() : 0;
    const bool mainKept = opd_cdsp_is_kept(pairs, bytes, kCdspMain);
    const bool dtbKept = opd_cdsp_is_kept(pairs, bytes, kCdspDtb);
    if (chosen) chosen->release();
    uint64_t base, end;
    unsigned conflicts = 0, runs = 0;
    while (arm_vm_outside_range(runs, &base, &end)) {
        ++runs;
        if (opd_cdsp_overlaps(base, end)) {
            ++conflicts;
            sm8845_usbcon_printf("[cdsp] XNU conflict 0x%llx..0x%llx\r\n", base, end);
        }
    }
    sm8845_usbcon_printf("[cdsp] kept main=%u dtb=%u vm_runs=%u conflicts=%u\r\n",
                         mainKept, dtbKept, runs, conflicts);
    return mainKept && dtbKept && !conflicts;
}

// CDSP has no auto-boot path. Only the rproc worker mutates this state.
struct CdspResources {
    enum { Cx, Mxc, Nsp, Compute, Crypto, Xo, Count };
    uint32_t addr[Count];
    uint32_t level[3];
};
CdspResources gCdspRes = {};
OpdGlinkHandle *gCdspRpc = nullptr;
opd2515_cdsp::ColdStart gCdspStart{};
struct CdspRpcState {
    Window smmu;
    uint64_t root;
    IOBufferMemoryDescriptor *allocation;
    uint8_t *page;
    uint32_t seq;
    uint64_t pending;
    int32_t result;
    bool attached, poisoned;
    uint32_t unsolicited, badSize, stale, badVersion, early, badFlags;
};
CdspRpcState gCdspCall = {};

bool cdspInspectImage(const OpdCdspImage &region, FwImg &img) {
    const ScmResult supported = callScm(QCOM_SCM_PAS_IS_SUPPORTED, qcom_scm_args(1, 0, 0, 0), region.pas, 0, 0);
    sm8845_usbcon_printf("[cdsp] %s PAS=%u supported x0=%lld x1=0x%llx\r\n",
                         region.spec, region.pas, supported.x0, supported.x1);
    int rc = openFwImg(img, region.spec);
    if (rc) {
        sm8845_usbcon_printf("[cdsp] %s open/parse rc=%d\r\n", region.spec, rc);
    } else {
        rc = opd_cdsp_check_image(&img.mdt, region);
        sm8845_usbcon_printf("[cdsp] %s bytes=%llu elf=%u ph=%u reloc=%u min=0x%llx span=0x%llx base=0x%llx size=0x%llx placement=%d\r\n",
                             region.spec, img.size, img.mdt.elf64 ? 64u : 32u, img.mdt.count,
                             img.mdt.relocatable, img.mdt.min_address, qcom_mdt_span(&img.mdt),
                             region.base, region.size, rc);
    }
    return !rc && supported.x0 == 0 && supported.x1 == 1;
}

bool cdspInspectResources(CdspResources &res) {
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    bool ok = db && readCmdDbCopy(db);
    if (!ok) {
        sm8845_usbcon_printf("[cdsp] cmd-db read failed\r\n");
    } else {
        static const char *const names[CdspResources::Count] = {"cx.lvl", "mxc.lvl", "nsp.lvl", "CO0", "CE0", "xo.lvl"};
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            QcomRpmhResource r = {};
            int rc = qcom_cmd_db_find(db, kCmdDbSize, names[i], &r);
            uint32_t index = 0;
            if (!rc && i < 3) rc = qcom_rpmh_level_index(&r, 0x180, &index);
            sm8845_usbcon_printf("[cdsp] %s addr=0x%x rc=%d idx=%u level=%u\r\n",
                                 names[i], r.address, rc, index, i < 3 && !rc ? r.levels[index] : 0u);
            if (rc || (i < 3 && r.levels[index] < 0x180)) ok = false;
            res.addr[i] = r.address;
            if (i < 3) res.level[i] = index;
        }
    }
    if (db) IOFreeData(db, kCmdDbSize);
    return ok;
}

bool cdspMayStart() {
    if (!opd_npu_accepting()) return false;
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const bool off = opd2515_buttons_is_screen_off();
    if (ns < 90000000000ULL || off) return false;
    Opd2515DpuTelemetry dpu = {};
    opd2515_dpu_get_telemetry(&dpu);
    return opd2515_cdsp::startWindow(ns, off, dpu.directLive, dpu.blLevel) && opd_npu_accepting();
}

opd2515_cdsp::Result cdspLoadState(bool on) {
    using opd2515_cdsp::Result;
    const char *msg = on ? "{class: image, res: load_state, name: cdsp, val: on}" :
                           "{class: image, res: load_state, name: cdsp, val: off}";
    const int rc = qcom_qmp_send(&gQmp, msg);
    if (rc != QcomQmpSending) {
        sm8845_usbcon_printf("[cdsp] load_state=%u send rc=%d\r\n", on, rc);
        return Result::Skipped;
    }
    const bool ack = waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen; });
    if (!ack) qcom_qmp_abandon(&gQmp);
    sm8845_usbcon_printf("[cdsp] load_state=%u ack=%u\r\n", on, ack);
    return ack ? Result::Confirmed : Result::Unconfirmed;
}

// The shared rail voter takes gRailLock before gRpmhLock. Raise MXC before
// CX/NSP, drop it only after their release, never while holding gRpmhLock.
// A release retries its hardware command only, never the software decrement.
opd2515_cdsp::Result cdspSetVote(opd2515_cdsp::Vote vote, bool on) {
    using namespace opd2515_cdsp;
    if (vote == Vote::Load) return cdspLoadState(on);
    if (vote == Vote::Rails && !on) {
        return gCdspStart.rails.drop(gWpssVotes.held, [] {
            const auto &r = gCdspRes;
            const uint32_t addr[] = {r.addr[CdspResources::Cx], r.addr[CdspResources::Nsp]};
            const uint32_t vals[] = {0, 0};
            IOLockLock(gRpmhLock);
            const int rc = rpmhDirectTcs1Locked(addr, vals, 2, "cdsp rails release");
            IOLockUnlock(gRpmhLock);
            return rc;
        }, [] { return opd2515_rail_need(opd2515_rails::kCdsp, 0, 0, 0); });
    }
    if (vote == Vote::Rails) {
        if (gWpssVotes.held || !opd_npu_accepting()) return Result::Skipped;
        if (opd2515_rail_need(opd2515_rails::kCdsp, 0, opd2515_rails::kTurbo, 0))
            return Result::Unconfirmed;
    }
    IOLockLock(gRpmhLock);
    if (on && !opd_npu_accepting()) {
        IOLockUnlock(gRpmhLock);
        // MXC may already be raised. The start owner must run rollback.
        return vote == Vote::Rails ? Result::Unconfirmed : Result::Skipped;
    }
    const auto &r = gCdspRes;
    int rc = 0;
    if (vote == Vote::Ce0) {
        if (ce0NeedsWrite(gCe0RefCount, on, gCdspStart.ceRetry)) {
            const uint32_t val = bcmValue(on);
            rc = rpmhDirectTcs1Locked(&r.addr[CdspResources::Crypto], &val, 1,
                                      on ? "cdsp CE0 on" : "cdsp CE0 release");
        }
    } else if (vote == Vote::Bus) {
        const uint32_t addr[] = {r.addr[CdspResources::Compute], r.addr[CdspResources::Xo]};
        const uint32_t vals[] = {on ? kBcmCommit | kBcmValid | 1u : kBcmCommit, on ? 3u : 0u};
        rc = rpmhDirectTcs1Locked(addr, vals, 2, on ? "cdsp CO0/XO on" : "cdsp CO0/XO release");
    } else {
        const uint32_t addr[] = {r.addr[CdspResources::Cx], r.addr[CdspResources::Nsp]};
        const uint32_t vals[] = {r.level[CdspResources::Cx], r.level[CdspResources::Nsp]};
        gCdspStart.rails.pairPending = true; // even a timed-out vote may have reached hardware
        rc = rpmhDirectTcs1Locked(addr, vals, 2, "cdsp rails on");
    }
    IOLockUnlock(gRpmhLock);
    return rc ? Result::Unconfirmed : Result::Confirmed;
}

bool releaseCdspVotes(bool rollback) {
    const bool ok = gCdspStart.release(rollback, cdspSetVote);
    sm8845_usbcon_printf("[cdsp] proxy release rollback=%u pending=0x%x confirmed=%u\r\n",
                         rollback, gCdspStart.pending, ok);
    return ok;
}

bool cdspColdPartition(EdgeState &e) {
    // The observed cold AlorP partition contains only an idle APPS descriptor
    // and TX FIFO. Never reset another boot's SMEM or interpret stale READY.
    int rc = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kCdspPid, &e.part);
    if (rc) {
        sm8845_usbcon_printf("[cdsp] partition rc=%d\r\n", rc);
        return false;
    }
    const uint16_t absent[] = {kCdspIn, kCdspOut, kItemGlinkRx};
    for (uint16_t item : absent) {
        uint32_t offset, size;
        rc = qcom_smem_find(&gSmem, &e.part, item, &offset, &size);
        // An aborted pre-PAS start can leave only our own outbound item.
        // Never adopt an outbound item discovered on the first census.
        if (item == kCdspOut && e.p2p.out) {
            if (rc || size < QCOM_SMP2P_ITEM_BYTES || e.stopEntry < 0 ||
                findSmemItem(e.part, item, &size) != reinterpret_cast<volatile uint8_t *>(e.p2p.out))
                return false;
            continue;
        }
        if (rc != QcomSmemMissing) {
            sm8845_usbcon_printf("[cdsp] not cold: item=%u lookup=%d\r\n", item, rc);
            return false;
        }
    }
    uint32_t descSize = 0, txSize = 0;
    volatile uint8_t *desc = findSmemItem(e.part, kItemGlinkDesc, &descSize);
    volatile uint8_t *tx = findSmemItem(e.part, kItemGlinkTx, &txSize);
    if (!desc || descSize < 16 || !tx || txSize != kGlinkFifoSize ||
        mmioRd32(desc, 0) || mmioRd32(desc, 4) || mmioRd32(desc, 8) || mmioRd32(desc, 12)) {
        sm8845_usbcon_printf("[cdsp] unexpected GLINK descriptor or FIFO desc=%u tx=%u\r\n", descSize, txSize);
        return false;
    }
    return true;
}

bool cdspAuth(FwImg &img, const OpdCdspImage &region) {
    if (!cdspMayStart()) return false;
    const PasGate gate{cdspMayStart, gCdspStart.attempted};
    int rc = authFwHeader(img, region.pas, region.base, &gate);
    if (!rc) rc = loadFwSegments(img, region.base, region.size, opd_npu_accepting);
    if (rc) {
        sm8845_usbcon_printf("[cdsp] PAS=%u init/load rc=%d\r\n", region.pas, rc);
        return false;
    }
    const auto r = callScm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), region.pas, 0, 0, &gate);
    sm8845_usbcon_printf("[cdsp] PAS=%u AUTH_AND_RESET x0=%lld x1=0x%llx\r\n", region.pas, r.x0, r.x1);
    return !r.x0 && !r.x1;
}

bool cdspLinkReady() {
    const auto &e = gEdges[OPD_EDGE_CDSP];
    return opd2515_rproc::cdspLinkUp(e.slaveBits,
        e.glinkStarted && e.glink.version_agreed && !e.glink.broken && e.glink.rx_messages,
        gCdspRpc && gCdspRpc->glink && gCdspRpc->glink->up,
        gCdspStart.proxiesReleased());
}

bool cdspConnected() {
    return gCdspStart.running && cdspLinkReady();
}

void serviceCdsp(uint32_t bits) {
    auto &edge = gEdges[OPD_EDGE_CDSP];
    if (bits & (kEvCdspSmp2p | kEvCdspGlink)) serviceEdgeSmp2p(edge);
    if (bits & (kEvCdspGlink | kEvSend)) {
        applyEdgeClients(edge);
        serviceEdgeGlink(edge);
    }
    if (gCdspRpc) {
        opd_npu_pump(gEdges[OPD_EDGE_CDSP].glink, gCdspRpc->glink, cdspConnected());
    }
}

void cdspStatus() {
    const auto &e = gEdges[OPD_EDGE_CDSP];
    sm8845_usbcon_printf("[cdsp] status attempted=%u slave=0x%x handover=%u released=%u ver=%u rx=%u tx=%u rx_fifo=%u irq=%u/%u broken=%u drops=%u unexpected=%u pending=0x%x link=%s\r\n",
                         gCdspStart.attempted, e.slaveBits, e.handedOver, e.handedOver && gCdspStart.proxiesReleased(),
                         e.glink.version_agreed, e.glink.rx_messages, e.glink.tx_messages,
                         e.glink.rx.length, e.smp2pIrqs, e.rxIrqs, e.glink.broken,
                         e.glink.dropped, gCdspCall.unsolicited, gCdspStart.pending, cdspConnected() ? "UP" : "DOWN");
    opd_npu_status();
    if (gCdspCall.seq)
        sm8845_usbcon_printf("[cdsp] rpc jobs=%u attached=%u poisoned=%u bad_size=%u stale=%u bad_version=%u early=%u bad_flags=%u\r\n",
                             gCdspCall.seq, gCdspCall.attached, gCdspCall.poisoned, gCdspCall.badSize,
                             gCdspCall.stale, gCdspCall.badVersion, gCdspCall.early, gCdspCall.badFlags);
}

// Called on the same rproc worker that runs cdspInvoke; never sleep in this callback.
void cdspReceive(void *, const uint8_t *data, uint32_t len) {
    using namespace opd2515_cdsp;
    if (opd_npu_receive(data, len)) return;
    auto &rpc = gCdspCall;
    if (!rpc.pending) {
        if (++rpc.unsolicited <= 4)
            sm8845_usbcon_printf("[cdsp] unsolicited FastRPC bytes=%u count=%u\r\n", len, rpc.unsolicited);
        return;
    }
    const auto kind = decode(data, len, rpc.pending, rpc.result);
    switch (kind) {
    case Reply::Complete: rpc.pending = 0; return;
    case Reply::Size: ++rpc.badSize; break;
    case Reply::Context: ++rpc.stale; break;
    case Reply::Version: ++rpc.badVersion; break;
    case Reply::Early: ++rpc.early; return;
    case Reply::Flags: ++rpc.badFlags; break;
    }
    sm8845_usbcon_printf("[cdsp] ignored reply kind=%u bytes=%u expected=0x%llx\r\n",
                         static_cast<unsigned>(kind), len, rpc.pending);
}

// One cold start per RAM session. No SMMU, no user PD, no compute submissions.
__attribute__((noinline))
bool startCdsp(FwImg &dtb, FwImg &main) {
    auto &e = gEdges[OPD_EDGE_CDSP];
    if (!gIrqsAttached || !gEdges[OPD_EDGE_WPSS].handedOver || !ensureAossOpen() || !cdspColdPartition(e)) {
        sm8845_usbcon_printf("[cdsp] cold start blocked: irq=%u wpss_handover=%u qmp=%u\r\n",
                             gIrqsAttached, gEdges[OPD_EDGE_WPSS].handedOver, gQmpOpen);
        return false;
    }
    if (!cdspMayStart()) return false;
    const OpdGlinkClient rpc = {nullptr, cdspReceive};
    if (!gCdspRpc) gCdspRpc = opd2515_glink_register(OPD_EDGE_CDSP, "fastrpcglink-apps-dsp", 1024, 8, 1, &rpc, nullptr);
    if (!gCdspRpc) {
        sm8845_usbcon_printf("[cdsp] FastRPC channel allocation failed\r\n");
        return false;
    }
    if (!cdspMayStart()) return false;
    if (!e.p2p.out) {
        int rc = allocSmemItem(e.part, kCdspOut, QCOM_SMP2P_ITEM_BYTES);
        uint32_t size = 0;
        volatile uint8_t *out = findSmemItem(e.part, kCdspOut, &size);
        if (rc || !out || size < QCOM_SMP2P_ITEM_BYTES) {
            sm8845_usbcon_printf("[cdsp] SMP2P out rc=%d size=%u\r\n", rc, size);
            return false;
        }
        qcom_smp2p_init_out(&e.p2p, reinterpret_cast<volatile uint32_t *>(out), 0, kCdspPid);
        e.stopEntry = qcom_smp2p_add_entry(&e.p2p, "master-kernel");
        if (e.stopEntry < 0) {
            sm8845_usbcon_printf("[cdsp] SMP2P master-kernel allocation failed\r\n");
            return false;
        }
        mmioWr32(gIpccW.va, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(kCdspClient, QCOM_IPCC_SIGNAL_SMP2P));
        mmioWr32(gIpccW.va, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(kCdspClient, QCOM_IPCC_SIGNAL_GLINK_QMP));
        kickEdgeSmp2p(e);
    }

    if (!gCdspStart.acquire(cdspMayStart, cdspSetVote) ||
        !cdspAuth(dtb, kCdspDtb) || !cdspAuth(main, kCdspMain)) return false;
    e.partValid = true;
    auto poll = [&] {
        serviceEdgeSmp2p(e);
        return cdspMayStart() && !(e.slaveBits & kSmp2pFatal) &&
               (!e.handedOver || gCdspStart.proxiesReleased() || releaseCdspVotes(false));
    };
    bool proceed = true;
    waitUntil(5000, [&] {
        proceed = poll();
        return !proceed || (e.slaveBits & kSmp2pReady);
    });
    if (!proceed || !opd2515_rproc::cdspReady(e.slaveBits)) {
        // Never force PAS_SHUTDOWN of an unknown PD or retry this boot.
        sm8845_usbcon_printf("[cdsp] no clean READY slave=0x%x; reboot before retry\r\n", e.slaveBits);
        return false;
    }
    sm8845_usbcon_printf("[cdsp] READY slave=0x%x\r\n", e.slaveBits);
    if (!cdspMayStart() || !startEdgeGlink(e)) return false;
    waitUntil(4000, [&] {
        proceed = poll();
        if (!proceed) return true;
        serviceEdgeGlink(e);
        return e.glink.broken || cdspLinkReady();
    });
    return gCdspStart.commit(proceed && cdspMayStart() && cdspLinkReady());
}

__attribute__((noinline))
void runCdsp(bool start) {
    if (start && gCdspStart.attempted) {
        sm8845_usbcon_printf("[cdsp] start refused: already attempted; use cdsp status\r\n");
        cdspStatus();
        return;
    }
    // Keep the same two checked handles through PAS. Both MDT tables are too
    // large for the kernel stack and are only used on the rproc worker.
    static FwImg dtbImage, mainImage;
    CdspResources res = {};
    sm8845_usbcon_printf("[cdsp] read-only slot=%s pid=%u ipcc=%u\r\n",
                         opd2515_fw_active_slot_name(), kCdspPid, kCdspClient);
    const bool memory = cdspMemoryAvailable();
    const bool smem = ensureMapped() && inspectPartitionReadOnly("CDSP", kCdspPid, kCdspIn, kCdspOut);
    const bool resources = cdspInspectResources(res);
    const bool dtb = cdspInspectImage(kCdspDtb, dtbImage);
    const bool main = cdspInspectImage(kCdspMain, mainImage);
    const bool ok = memory && smem && resources && dtb && main;
    sm8845_usbcon_printf("[cdsp] survey=%s memory=%u smem=%u resources=%u dtb=%u main=%u\r\n",
                         ok ? "PASS" : "BLOCKED", memory, smem, resources, dtb, main);
    if (start && ok && cdspMayStart()) {
        gCdspRes = res;
        const bool up = startCdsp(dtbImage, mainImage);
        if (!up && gCdspStart.pending) releaseCdspVotes(true);
        cdspStatus();
        sm8845_usbcon_printf("[cdsp] start=%s\r\n", up ? "LINK_UP" : "FAILED");
    }
    releaseFwImg(dtbImage);
    releaseFwImg(mainImage);
}

// The cold OPD2515 census has 80 banks / 128 SMRs. Leave the camera's
// first choice (CB10, SMR16) free. Never repurpose an occupied entry.
constexpr uint32_t kCdspBank = opd_npu::kRootBank, kCdspSmr = opd_npu::kRootSmr;
constexpr uint32_t kCdspCbOff = (128u + kCdspBank) * 4096u;
constexpr uint32_t kCdspSmrOff = 0x800u + 4u * kCdspSmr;
constexpr uint32_t kCdspRouteOff = 0xc00u + 4u * kCdspSmr;

bool cdspRouteFree(volatile uint8_t *base) {
    const uint32_t id0 = mmioRd32(base, 0x20), id1 = mmioRd32(base, 0x24);
    if (!opd_npu::standardStreams(id0, id1)) return false;
    if ((mmioRd32(base, kCdspSmrOff) >> 31) ||
        !smmuBankIsFree(base, 128, 4096, 128, kCdspBank)) return false;
    for (uint32_t i = 0; i < 128; ++i) {
        if (opd2515_cdsp::matchesStream(mmioRd32(base, 0x800 + 4 * i))) return false;
    }
    return true;
}

bool cdspContextLive(volatile uint8_t *base, uint64_t root) {
    const uint32_t cbar = opd2515_cdsp::kPage + 4 * kCdspBank;
    const uint32_t high = mmioRd32(base, cbar + 0x800);
    return mmioRd32(base, cbar) == kAudioCbar && high != UINT32_MAX && (high & 1u) &&
           opd2515_cdsp::rootContext(root, kCdspBank, [&](uint32_t off) {
               return mmioRd32(base, kCdspCbOff + off);
           });
}

bool cdspRouteLive() {
    const auto &rpc = gCdspCall;
    auto *base = rpc.smmu.va;
    if (!rpc.page || !base || !opd_npu::standardStreams(mmioRd32(base, 0x20), mmioRd32(base, 0x24)) ||
        !cdspContextLive(base, rpc.root)) return false;
    return mmioRd32(base, kCdspSmrOff) == (0x80000000u | opd2515_cdsp::kStream) &&
           (mmioRd32(base, kCdspRouteOff) & 0x300ffu) == kCdspBank &&
           (mmioRd32(base, kCdspCbOff) & 1u) &&
           !(mmioRd32(base, kCdspCbOff + 0x58u) & 0xc00001feu);
}

// The DSP can see exactly one 4 KiB page. Keep the page and tables wired for
// this boot, even on timeout: a late DMA must never hit recycled kernel memory.
__attribute__((noinline))
bool cdspMapControl() {
    using namespace opd2515_cdsp;
    auto &rpc = gCdspCall;
    if (rpc.allocation) return cdspRouteLive();
    if (!rpc.smmu.open(kSmmuPhys, kSmmuSize)) {
        sm8845_usbcon_printf("[cdsp] cannot map apps-smmu\r\n");
        return false;
    }
    auto *base = rpc.smmu.va;
    uint32_t before[4] = {}, after[4] = {};
    if (!cdspRouteFree(base) || !smmuUfsCensus(base, kPage, 128, 80, before, "before-cdsp", nullptr)) {
        sm8845_usbcon_printf("[cdsp] unsafe geometry, SID, CB%u or SMR%u occupied\r\n", kCdspBank, kCdspSmr);
        return false;
    }
    constexpr uint32_t bytes = 4 * kPage;
    auto *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
        bytes, 0x000000fffffff000ULL);
    if (!mem || mem->prepare() != kIOReturnSuccess) {
        if (mem) mem->release();
        sm8845_usbcon_printf("[cdsp] cannot wire control page\r\n");
        return false;
    }
    IOByteCount span = 0;
    const uint64_t pa = mem->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
    auto *va = static_cast<uint8_t *>(mem->getBytesNoCopy());
    if (!va || span < bytes || !mapRpcPage(reinterpret_cast<uint64_t *>(va), pa) || !cdspRouteFree(base)) {
        mem->complete();
        mem->release();
        sm8845_usbcon_printf("[cdsp] invalid DMA span or route changed\r\n");
        return false;
    }
    rpc.allocation = mem;
    rpc.root = pa;
    rpc.page = va + 3 * kPage;
    bzero(rpc.page, kPage);
    cleanToPoc(va, bytes);

    // Stage 1, 32-bit IOVA, 40-bit output, 4 KiB granule. AlorP's
    // qcom,actlr specifies 0x303 for the exact SID 0xc01 (mask 0).
    const uint32_t cbar = kPage + 4 * kCdspBank;
    auto *cb = base + kCdspCbOff;
    mmioWr32(base, cbar + 0x800, 1);
    mmioWr32(base, cbar, kAudioCbar);
    if (mmioRd32(base, cbar) != kAudioCbar || !(mmioRd32(base, cbar + 0x800) & 1)) {
        sm8845_usbcon_printf("[cdsp] context bank setup rejected\r\n");
        return false;
    }
    mmioWr32(cb, 0x04, kActlr);
    mmioWr32(cb, 0x10, 2u | (7u << 15));
    mmioWr32(cb, 0x20, static_cast<uint32_t>(pa));
    mmioWr32(cb, 0x24, static_cast<uint32_t>(pa >> 32) | (kCdspBank << 16));
    mmioWr32(cb, 0x30, (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u);
    mmioWr32(cb, 0x38, 0xf404ff44u);
    mmioWr32(cb, 0x3c, 0);
    mmioWr32(cb, 0x610, kCdspBank);
    mmioWr32(cb, 0x7f0, 0);
    for (unsigned i = 0; i < 1000 && (mmioRd32(cb, 0x7f4) & 1); ++i) IODelay(10);
    if ((mmioRd32(cb, 0x7f4) & 1) || !cdspRouteFree(base) || !cdspContextLive(base, pa)) {
        sm8845_usbcon_printf("[cdsp] TLB sync or route check failed\r\n");
        return false;
    }
    mmioWr32(cb, 0, (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | 1u);
    // Publish VALID last; TYPE=TRANSLATE only. No S2CR[0] access for writes.
    mmioWr32(base, kCdspRouteOff, kCdspBank);
    if ((mmioRd32(base, kCdspRouteOff) & 0x300ffu) != kCdspBank || !(mmioRd32(cb, 0) & 1)) {
        sm8845_usbcon_printf("[cdsp] translation not enabled\r\n");
        return false;
    }
    mmioWr32(base, kCdspSmrOff, 0x80000000u | kStream);
    sm8845_usbcon_printf("[cdsp] CB%u SMR%u=0x%x S2CR=0x%x ACTLR=0x%x FSR=0x%x\r\n",
        kCdspBank, kCdspSmr, mmioRd32(base, kCdspSmrOff), mmioRd32(base, kCdspRouteOff),
        mmioRd32(cb, 4), mmioRd32(cb, 0x58));
    return smmuUfsCensus(base, kPage, 128, 80, after, "after-cdsp", before) &&
           !memcmp(before, after, sizeof(before)) && cdspRouteLive();
}

__attribute__((noinline))
bool cdspInvoke(opd2515_cdsp::Method method, uint32_t wakeTicket = 0) {
    auto admitted = [&] { return wakeTicket ? opd_npu_checking(wakeTicket) : opd_npu_accepting(); };
    if (!admitted()) return false;
    using namespace opd2515_cdsp;
    auto &rpc = gCdspCall;
    auto &e = gEdges[OPD_EDGE_CDSP];
    if (!cdspConnected() || !cdspRouteLive() || rpc.pending || rpc.poisoned) {
        sm8845_usbcon_printf("[cdsp] RPC refused: link, route or pending job\r\n");
        return false;
    }
    const RpcMessage msg = pack(rpc.page, method, ++rpc.seq);
    cleanToPoc(rpc.page, kPage);
    rpc.result = INT32_MIN;
    int send = QcomGlinkAgain;
    const bool done = waitUntil(3000, [&] {
        serviceEdgeGlink(e);
        if (!cdspConnected() || !cdspRouteLive()) return true;
        if (send == QcomGlinkAgain) {
            if (!admitted()) return true;
            send = qcom_glink_send(&e.glink, gCdspRpc->glink, &msg, sizeof(msg));
            if (send == QcomGlinkOk) rpc.pending = msg.ctx;
        }
        return send != QcomGlinkAgain && !rpc.pending;
    });
    const uint32_t fsr = mmioRd32(rpc.smmu.va, kCdspCbOff + 0x58);
    sm8845_usbcon_printf("[cdsp] invoke handle=%u sc=0x%x ctx=0x%llx send=%d reply=%u ret=%d FSR=0x%x\r\n",
                         msg.handle, msg.sc, msg.ctx, send, !send && !rpc.pending, rpc.result, fsr);
    if (send == QcomGlinkAgain && !admitted()) return false;
    if (!done || send || rpc.pending || !cdspConnected() || !cdspRouteLive()) {
        rpc.poisoned = true;
        return false;
    }
    cleanToPoc(rpc.page, kPage);
    return rpc.result == 0;
}

void runCdspCaps() {
    using namespace opd2515_cdsp;
    auto &rpc = gCdspCall;
    if (!cdspConnected() || rpc.poisoned) {
        sm8845_usbcon_printf("[cdsp] caps=BLOCKED link=%u poisoned=%u\r\n", cdspConnected(), rpc.poisoned);
        return;
    }
    if (!cdspMapControl()) {
        rpc.poisoned = rpc.allocation != nullptr;
        sm8845_usbcon_printf("[cdsp] caps=BLOCKED mapping\r\n");
        return;
    }
    if (!rpc.attached) rpc.attached = cdspInvoke(Method::Attach);
    if (!rpc.attached || !cdspInvoke(Method::Capabilities)) {
        cdspStatus();
        sm8845_usbcon_printf("[cdsp] caps=FAILED stage=%s\r\n", rpc.attached ? "query" : "attach");
        return;
    }
    const auto caps = capabilities(rpc.page);
    if (caps.supportsV81()) opd_npu_publish(caps);
    sm8845_usbcon_printf("[cdsp] caps=%s arch=0x%x hvx64=%u hvx128=%u vtcm_page=%u vtcm_count=%u hmx_depth=%u hmx_spatial=%u unsigned_pd=%u\r\n",
                         caps.valid() ? "PASS" : "INVALID", caps.arch, caps.hvx64, caps.hvx128,
                         caps.page, caps.count, caps.depth, caps.spatial, caps.unsignedPd);
}


// Keep the CDSP paths out of the shared rproc worker stack frame.
__attribute__((noinline)) void cdspCommand(uint32_t cmd, uint32_t epoch) {
    IOLockLock(gCdspGate);
    if (cmd != kCmdCdspStatus && !opd_npu_command_current(epoch)) {
        IOLockUnlock(gCdspGate);
        return;
    }
    if (cmd == kCmdCdspStatus) cdspStatus();
    else if (cmd == kCmdCdspSurvey && opd_npu_accepting()) runCdsp(false);
    else if (cmd == kCmdCdspCaps && opd_npu_accepting()) runCdspCaps();
    else if (cmd == kCmdCdspStart || cmd == kCmdCdspDemand) {
        const bool demand = cmd == kCmdCdspDemand;
        bool probed = false;
        if (!cdspMayStart()) {
            if (!demand) sm8845_usbcon_printf("[cdsp] start refused: need awake, uptime >= 90 s and lit display\r\n");
        } else if (!gCdspStart.pending || releaseCdspVotes(true)) {
            if (!demand || !gCdspStart.attempted) runCdsp(true);
            if (demand && cdspMayStart() && cdspConnected()) {
                probed = true;
                runCdspCaps();
            }
        }
        const bool failed = gCdspStart.attempted && !gCdspStart.running;
        if (demand || failed) opd_npu_start_finished(failed || (probed && opd_npu_accepting()));
    }
    IOLockUnlock(gCdspGate);
}

// Only the rproc owner reads the edge. The stock CDSP has a stop bit, not
// a sleep bit: like ADSP, drain the client, do not request a PAS shutdown.
__attribute__((noinline)) void cdspWakeCheck() {
    IOLockLock(gCdspGate);
    const auto ticket = __atomic_exchange_n(&gCdspWakeTicket, 0u, __ATOMIC_ACQ_REL);
    if (opd_npu_checking(ticket)) {
        bool up = !gCdspStart.pending || releaseCdspVotes(true);
        if (up && gCdspStart.attempted) {
            EdgeState &e = gEdges[OPD_EDGE_CDSP];
            serviceEdgeSmp2p(e);
            serviceEdgeGlink(e);
            up = cdspConnected() && !gCdspCall.poisoned;
            if (up && gCdspCall.attached)
                up = cdspInvoke(opd2515_cdsp::Method::Capabilities, ticket) &&
                     opd2515_cdsp::capabilities(gCdspCall.page).supportsV81();
        }
        opd_npu_checked(ticket, up);
    }
    IOLockUnlock(gCdspGate);
}
