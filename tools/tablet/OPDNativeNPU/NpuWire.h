// SPDX-License-Identifier: BSD-2-Clause-Patent
// FastRPC reverse listener wire format adapted from sqlsec/Snapdragon-Hackintosh
// eaa3489, X1EFastRpcCore.c and libcdsprpc.c. Copyright (c) 2026 sqlsec and
// the Snapdragon Hackintosh contributors. File service here is read-only and
// accepts only snapshots opened by the host before the DSP process is created.
#pragma once

#include "opd_npu.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace opd_npu {

constexpr uint32_t kForegroundBytes = OPD_NPU_ARENA_BYTES - (2u << 20);
constexpr uint32_t kReturnHeader = kForegroundBytes;
constexpr uint32_t kCallHeader = kReturnHeader + 128;
constexpr uint32_t kCallBody = kCallHeader + 128;
constexpr uint32_t kCallCapacity = 64u << 10;
constexpr uint32_t kReturnBody = kCallBody + kCallCapacity;
constexpr uint32_t kReturnCapacity = OPD_NPU_ARENA_BYTES - kReturnBody;
constexpr const char *kSkel = "libopd_npu_skel.so";
constexpr const char *kShell = "fastrpc_shell_unsigned_3";

inline bool layout(OpdNpuInvokeIn &req, const opd_npu_input *in, uint32_t nin,
                   const opd_npu_output *out, uint32_t nout) {
    if ((nin && !in) || (nout && !out) || nin > OPD_NPU_MAX_ARGS || nout > OPD_NPU_MAX_ARGS - nin)
        return false;
    uint32_t at = 0;
    for (uint32_t i = 0; i < nin + nout; ++i) {
        const bool input = i < nin;
        size_t size = input ? in[i].bytes : out[i - nin].bytes;
        const void *ptr = input ? in[i].data : out[i - nin].data;
        if (!size) {
            req.args[i] = {};
            continue;
        }
        if (!ptr || size > kForegroundBytes - at) return false;
        req.args[i] = {at, static_cast<uint32_t>(size)};
        at += (static_cast<uint32_t>(size) + 127u) & ~127u;
    }
    return true;
}

struct File {
    const char *name = nullptr;
    const uint8_t *bytes = nullptr;
    uint32_t size = 0;
};

inline bool isHexagonElf(const uint8_t *b, size_t len, bool shell) {
    // ELF32, little-endian, ET_DYN (or an executable shell), EM_HEXAGON.
    return len >= 52 && !memcmp(b, "\177ELF\1\1\1", 7) && (b[16] == 3 || (shell && b[16] == 2)) &&
           b[17] == 0 && b[18] == 164 && b[19] == 0;
}

struct Input {
    const uint8_t *bytes;
    uint32_t size;
    uint32_t word(unsigned i = 0) const {
        uint32_t value;
        memcpy(&value, bytes + 4 * i, 4);
        return value;
    }
    std::string_view text() const {
        if (size < 2 || bytes[size - 1] || memchr(bytes, 0, size - 1)) return {};
        return {reinterpret_cast<const char *>(bytes), size - 1};
    }
};

inline bool decode(const uint8_t *p, uint32_t len, Input *args, uint32_t count) {
    uint32_t at = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (len - at < 4) return false;
        uint32_t size;
        memcpy(&size, p + at, 4);
        at += 4;
        if (size) at = (at + 7u) & ~7u;
        if (at > len || size > len - at) return false;
        args[i] = {p + at, size};
        at += size;
    }
    return true;
}

struct Reply {
    uint8_t *dst;
    uint32_t capacity;
    uint32_t used = 0;
    bool write(const void *data, uint32_t size, uint32_t field) {
        if (size > field || capacity - used < 4) return false;
        uint32_t base = used + 4;
        if (field) base = (base + 7u) & ~7u;
        if (base > capacity || field > capacity - base) return false;
        memcpy(dst + used, &field, 4);
        memset(dst + used + 4, 0, base - used - 4);
        if (size) memcpy(dst + base, data, size);
        if (field > size) memset(dst + base + size, 0, field - size);
        used = base + field;
        return true;
    }
    template<class T> bool put(const T &v) { return write(&v, sizeof(v), sizeof(v)); }
};

enum ReverseCode : uint32_t {
    Success = 0, Failed = 1, NoSpace = 2, Unsupported = 5, BadArgs = 7, FdUnavailable = 0x14, NotFound = 0x17
};

class FileService {
    struct OpenFile {
        const File *file = nullptr;
        uint32_t pos = 0;
        bool eof = false;
    };
    const File *files;
    size_t count;
    std::array<OpenFile, 32> handles{};

    const File *lookup(std::string_view path) const {
        // These are names in the DSP's virtual namespace, never host paths.
        constexpr std::string_view prefixes[] = {
            "./", "file:///", "/dsp/", "/vendor/dsp/cdsp/", "/vendor/lib/rfsa/adsp/", "/"
        };
        for (auto prefix : prefixes) {
            if (path.substr(0, prefix.size()) == prefix) {
                path.remove_prefix(prefix.size());
                break;
            }
        }
        if (path.empty() || path.find('/') != path.npos) return nullptr;
        for (size_t i = 0; i < count; ++i)
            if (files[i].name && path == files[i].name) return &files[i];
        return nullptr;
    }

    ReverseCode call(uint32_t handle, uint32_t sc, const uint8_t *wire, uint32_t len, Reply &reply) {
        uint32_t method = (sc >> 24) & 31u, nin = (sc >> 16) & 255u, nout = (sc >> 8) & 255u;
        Input args[8]{};
        if ((sc & 255u) || nin > 8 || nout > 2 || len > kCallCapacity ||
            !decode(wire, len, args, nin)) return BadArgs;

        if (handle == 0) { // remotectl: the only local interface is apps_std
            if (!nin || args[0].size < 8 || nout != 2) return BadArgs;
            const uint32_t errorBytes = args[0].word(1);
            if (method == 0) {
                if (nin != 2 || args[1].text() != "apps_std") return Unsupported;
                const uint32_t result[] = {1, 0};
                if (!reply.put(result)) return NoSpace;
            } else if (method == 1) {
                if (args[0].word() != 1) return BadArgs;
                if (!reply.put(0u)) return NoSpace;
            } else return Unsupported;
            return reply.write(nullptr, 0, errorBytes) ? Success : NoSpace;
        }

        if (handle != 1) return Unsupported;
        if (method == 15) return Success; // print_string; no host logging of untrusted strings
        if (!nin || args[0].size < 4) return BadArgs;
        const uint32_t id = args[0].word();
        // The V81 loader first tries apps_std_fopen_with_env_fd (QAIC
        // escape 36). Its output is a mapped fd and length, not a FILE
        // handle. _rtld_map_object accepts 0x14 or 0x0d for the normal
        // stream path; generic Unsupported terminates loading.
        const bool fdProbe = method == 31 && id == 36 && args[0].size != 4;
        if (method == 0 || method == 19 || fdProbe) {
            const unsigned path = method == 0 ? 1 : 3;
            if (nin != path + 2 || nout != 1) return BadArgs;
            if (fdProbe) {
                if (args[0].size != 20) return BadArgs;
                for (unsigned i = 1; i < nin; ++i)
                    if (args[0].word(i) != args[i].size || args[i].text().empty()) return BadArgs;
            }
            const auto mode = args[path + 1].text();
            if (mode != "rb" && mode != "r") return Unsupported;
            const File *file = lookup(args[path].text());
            if (!file) return NotFound;
            if (fdProbe) return FdUnavailable;
            for (uint32_t fd = 1; fd < handles.size(); ++fd) {
                if (handles[fd].file) continue;
                if (!reply.put(fd)) return NoSpace;
                handles[fd] = {file, 0, false};
                return Success;
            }
            return NoSpace;
        }
        if (method == 16) { // getenv: never consult the host environment
            if (nin != 2 || nout != 2 || args[0].size < 8) return BadArgs;
            auto name = args[1].text();
            if (name != "ADSP_LIBRARY_PATH" && name != "DSP_LIBRARY_PATH") return NotFound;
            const char path[] = "/dsp";
            uint32_t capacity = args[0].word(1);
            if (!reply.put(static_cast<uint32_t>(sizeof(path)))) return NoSpace;
            const uint32_t copy = capacity >= sizeof(path) ? sizeof(path) : 0;
            return reply.write(path, copy, capacity) ? Success : NoSpace;
        }
        if (method == 22 || method == 31) { // fileExists or stat; reject destructive escapes
            // Only the two-input stat shape may reach lookup. A legacy
            // non-escaped stat has a single length word, not a selector.
            if (method == 31 && id != 31 && !(nin == 2 && args[0].size == 4 && id == args[1].size))
                return Unsupported;
            if (nin != 2 || nout != 1) return BadArgs;
            const File *file = lookup(args[1].text());
            if (method == 22) return reply.put(static_cast<uint8_t>(file != nullptr)) ? Success : NoSpace;
            if (!file) return NotFound;
            const uint64_t stat[12] = {0, 1, static_cast<uint64_t>(file - files + 1),
                                       (1ULL << 32) | 0100444u, 0, file->size};
            return reply.put(stat) ? Success : NoSpace;
        }

        if (!id || id >= handles.size() || !handles[id].file) return Failed;
        auto &fd = handles[id];
        switch (method) {
        case 2: return Success; // fflush on a read-only file
        case 3: fd = {}; return Success;
        case 4: { // fread -> {read, eof}, bytes[capacity]
            if (args[0].size < 8 || nout != 2) return BadArgs;
            uint32_t want = args[0].word(1);
            const uint32_t left = fd.file->size - fd.pos;
            uint32_t read = left < want ? left : want;
            const uint32_t result[] = {read, read < want};
            if (!reply.put(result) || !reply.write(fd.file->bytes + fd.pos, read, want)) return NoSpace;
            fd.pos += read;
            fd.eof = read < want;
            return Success;
        }
        case 8: return reply.put(fd.pos) ? Success : NoSpace;
        case 9: { // fseek
            if (args[0].size < 12 || args[0].word(2) > 2) return BadArgs;
            const uint32_t whence = args[0].word(2);
            const int64_t base = whence == 0 ? 0 : whence == 1 ? fd.pos : fd.file->size;
            const int64_t pos = base + static_cast<int32_t>(args[0].word(1));
            if (pos < 0 || pos > fd.file->size) return BadArgs;
            fd.pos = static_cast<uint32_t>(pos);
            fd.eof = false;
            return Success;
        }
        case 10: return reply.put(static_cast<uint64_t>(fd.file->size)) ? Success : NoSpace;
        case 12: return reply.put(static_cast<uint32_t>(fd.eof)) ? Success : NoSpace;
        default: return Unsupported;
        }
    }

public:
    FileService(const File *source, size_t n) : files(source), count(n) {}
    ReverseCode dispatch(uint32_t handle, uint32_t sc, const uint8_t *wire, uint32_t len,
                         uint8_t *out, uint32_t cap, uint32_t &written) {
        Reply reply{out, cap};
        ReverseCode rc = call(handle, sc, wire, len, reply);
        written = rc == Success ? reply.used : 0;
        return rc;
    }
};
} // namespace opd_npu
