// SPDX-License-Identifier: BSD-2-Clause-Patent
// A surface ID is not a capability. In the system service it is valid only
// with the live kernel request that pinned the submitter's referenced buffers.
// The stand-alone model check uses IOSurfaces it creates and retains itself.
class AneSurfaceScope {
    io_connect_t conn_;
    uint64_t request_;
    const std::vector<IOSurfaceRef> *local_ = nullptr;
    AneSurfaceScope *previous_ = current;
public:
    inline static thread_local AneSurfaceScope *current = nullptr;

    AneSurfaceScope(io_connect_t connection, uint64_t request)
        : conn_(connection), request_(request) { current = this; }
    explicit AneSurfaceScope(const std::vector<IOSurfaceRef> &owned, uint64_t ticket = 0)
        : conn_(0), request_(ticket), local_(&owned) { current = this; }
    AneSurfaceScope(const AneSurfaceScope &) = delete;
    AneSurfaceScope &operator=(const AneSurfaceScope &) = delete;
    ~AneSurfaceScope() { current = previous_; }

    uint64_t request_id() const { return request_; }
    IOSurfaceRef local(uint32_t sid) const {
        if (local_) for (auto surface : *local_)
            if (surface && IOSurfaceGetID(surface) == sid) return surface;
        return nullptr;
    }

    bool transfer(uint32_t sid, uint32_t op, void *ptr, size_t count, size_t &cap) const {
        cap = 0;
        if (!sid || count > OPD_ANE_MAX_BYTES || (count && !ptr)) return false;
        if (auto s = local(sid)) {
            cap = IOSurfaceGetAllocSize(s);
            if (count > cap || cap > OPD_ANE_MAX_BYTES) return false;
            if (!count) return true;
            const uint32_t flags = op == OpdAneRead ? kIOSurfaceLockReadOnly : 0;
            if (IOSurfaceLock(s, flags, nullptr)) return false;
            void *base = IOSurfaceGetBaseAddress(s);
            if (base) {
                if (op == OpdAneRead) memcpy(ptr, base, count);
                else memcpy(base, ptr, count);
            }
            const auto kr = IOSurfaceUnlock(s, flags, nullptr);
            return base && !kr;
        }
        if (!conn_ || !request_) return false;
        OpdAneTransferIn in{request_, sid, op, count, reinterpret_cast<uintptr_t>(ptr)};
        OpdAneTransferOut out{};
        size_t size = sizeof(out);
        const auto kr = IOConnectCallStructMethod(conn_, OpdAneTransfer, &in, sizeof(in), &out, &size);
        if (kr || size != sizeof(out) || out.bytesDone != count ||
            !out.surfaceCap || out.surfaceCap < count || out.surfaceCap > OPD_ANE_MAX_BYTES) {
            fprintf(stderr, "OPD_ANE transfer op=%u bytes=%zu kr=%#x done=%llu cap=%llu\n",
                    op, count, kr, out.bytesDone, out.surfaceCap);
            return false;
        }
        cap = out.surfaceCap;
        return true;
    }
};

static bool dsp_query_iosurface_size(uint32_t sid, size_t &cap) {
    auto *scope = AneSurfaceScope::current;
    return scope && scope->transfer(sid, OpdAneRead, nullptr, 0, cap);
}

static bool dsp_read_iosurface_bytes(uint32_t sid, std::vector<uint8_t> &out) {
    size_t cap = 0;
    if (!dsp_query_iosurface_size(sid, cap)) return false;
    out.resize(cap);
    return AneSurfaceScope::current->transfer(sid, OpdAneRead, out.data(), out.size(), cap);
}

static bool dsp_write_iosurface_bytes(uint32_t sid, const uint8_t *data, size_t n, size_t *cap = nullptr) {
    auto *scope = AneSurfaceScope::current;
    size_t size = 0;
    bool ok = scope && n && scope->transfer(sid, OpdAneWrite, const_cast<uint8_t *>(data), n, size);
    if (cap) *cap = size;
    return ok;
}
