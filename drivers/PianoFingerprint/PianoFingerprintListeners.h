// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "PianoFingerprintWire.h"

namespace pianofp::listener {

using wire::get32;
using wire::put32;
using wire::put64;
constexpr uint32_t kFsMaxData = 0x4e20, kGpfsMaxData = 0x7def0;
constexpr uint32_t kBackupMax = 0x1f8000, kMaxFds = 64;
constexpr int kMissing = 2, kIoError = 5, kBadFd = 9, kInvalidArg = 22, kUnsupported = 38;
enum OpenFlags : uint32_t {
    kAccessMask = 3, kCreate = 0x40, kExclusive = 0x80, kTruncate = 0x200,
    kAppend = 0x400, kSync = 0x101000, kAllowed = 0x1016c3
};
enum FsOp : uint32_t {
    kOpen = 0x202, kRead = 0x207, kWrite = 0x208, kClose = 0x209, kSeek = 0x20a,
    kRemove = 0x20c, kFstat = 0x20e, kFlush = 0x216, kRename = 0x217, kError = 0x21c
};

struct Path { char bytes[PIANO_FP_PATH_BYTES]; };

inline bool path(const uint8_t *in, Path &out) {
    const auto *end = wire::terminator(in, PIANO_FP_PATH_BYTES);
    if (!end) return false;
    if (*in == '/') ++in;
    auto *dst = out.bytes;
    for (auto *start = in;;) {
        auto *p = start;
        for (; p != end && *p != '/'; ++p) {
            const unsigned c = *p;
            if (c < 32 || c > 126 || c == '"' || c == '*' || c == ':' || c == '<' ||
                c == '>' || c == '?' || c == '\\' || c == '|') return false;
        }
        const size_t n = size_t(p - start);
        if (!n || (start[0] == '.' && (n == 1 || (n == 2 && start[1] == '.')))) return false;
        memcpy(dst, start, n);
        dst += n;
        if (p == end) break;
        *dst++ = '/';
        start = p + 1;
    }
    *dst = 0;
    return true;
}

inline bool storageRoot(const char *in, char (&out)[PIANO_FP_PATH_BYTES]) {
    constexpr char base[] = PIANO_FP_STORAGE_BASE;
    if (!*in) in = PIANO_FP_STORAGE_DEFAULT;
    const auto *end = wire::terminator(in, PIANO_FP_PATH_BYTES);
    if (!end || size_t(end - in) < sizeof(base) || memcmp(in, base, sizeof(base) - 1)) return false;
    // A small private copy lets path() validate a fixed-width field.
    Path relative = {}, checked = {};
    const char *suffix = in + sizeof(base) - 1;
    if (*suffix == '/') return false;
    memcpy(relative.bytes, suffix, size_t(end - suffix));
    if (!path(reinterpret_cast<const uint8_t *>(relative.bytes), checked)) return false;
    memset(out, 0, sizeof(out));
    memcpy(out, in, size_t(end - in));
    return true;
}

struct Stat {
    uint64_t fileId, size, blocks;
    uint32_t mode, links;
    uint32_t accessSec, accessNsec, modifySec, modifyNsec, changeSec, changeNsec;
};

inline bool validOpenFlags(uint32_t flags) {
    const uint32_t access = flags & kAccessMask;
    return !(flags & ~kAllowed) && access != kAccessMask &&
           (!(flags & (kTruncate | kAppend)) || access) &&
           (!(flags & kExclusive) || (flags & kCreate));
}

inline void packStat(uint8_t *data, const Stat &s, int error) {
    memset(data + 4, 0, 0x64);
    put32(data + 0x64, error ? UINT32_MAX : 0);
    if (error) return;
    put32(data + 0x10, uint32_t(s.fileId));
    put32(data + 0x14, s.mode);
    put32(data + 0x18, s.links);
    put64(data + 0x30, s.size);
    put64(data + 0x3c, s.blocks);
    put32(data + 0x44, s.accessSec);
    put32(data + 0x48, s.accessNsec);
    put32(data + 0x4c, s.modifySec);
    put32(data + 0x50, s.modifyNsec);
    put32(data + 0x54, s.changeSec);
    put32(data + 0x58, s.changeNsec);
    put64(data + 0x5c, s.fileId);
}

// Backend methods return positive wire errno and report transferred bytes
// independently. Buffers are reused by the secure listener for each request.
template<class Backend> bool dispatchFs(uint8_t *data, uint32_t size, Backend &fs, uint32_t &lastError) {
    if (size < wire::kFsBytes) return false;
    const uint32_t cmd = get32(data), fd = get32(data + 4);
    Path first, second;
    uint32_t value = 0;
    int error = 0;
    switch (cmd) {
        case kOpen: {
            const uint32_t flags = get32(data + 0x104);
            error = path(data + 4, first) && validOpenFlags(flags) ? fs.open(first, flags, value) : kInvalidArg;
            break;
        }
        case kRead: {
            const uint32_t count = get32(data + 8);
            memset(data + 4, 0, kFsMaxData);
            error = count <= kFsMaxData ? fs.read(fd, data + 4, count, value) : kInvalidArg;
            put32(data + 0x4e24, error ? UINT32_MAX : value);
            break;
        }
        case kWrite: {
            const uint32_t count = get32(data + 0x4e28);
            error = count <= kFsMaxData ? fs.write(fd, data + 8, count, value) : kInvalidArg;
            break;
        }
        case kClose:
            error = fs.close(fd);
            break;
        case kSeek: {
            const uint32_t whence = get32(data + 0xc);
            error = whence <= 2 ? fs.seek(fd, int32_t(get32(data + 8)), whence, value) : kInvalidArg;
            break;
        }
        case kRemove:
            error = path(data + 4, first) ? fs.remove(first) : kInvalidArg;
            break;
        case kFstat: {
            Stat info = {};
            error = fs.stat(fd, info);
            packStat(data, info, error);
            break;
        }
        case kFlush:
            error = fs.flush(fd);
            break;
        case kRename:
            error = path(data + 4, first) && path(data + 0x104, second) ? fs.rename(first, second) : kInvalidArg;
            break;
        case kError:
            value = lastError;
            break;
        default:
            error = kUnsupported;
            break;
    }
    if (error) lastError = uint32_t(error);
    if (cmd != kRead && cmd != kFstat) put32(data + 4, error ? UINT32_MAX : value);
    return true;
}

template<class Backend> bool dispatchGpfs(uint8_t *data, uint32_t size, Backend &fs, uint32_t &lastError) {
    if (size < wire::kGpfsBytes) return false;
    const uint32_t cmd = get32(data);
    Path first, second;
    uint32_t value = 0;
    int error = kInvalidArg;
    if (cmd == 0xc) {
        error = kMissing;
    } else if (cmd <= 0xb && path(data + 4, first)) {
        const int32_t offset = int32_t(get32(data + 0x104));
        const uint32_t count = get32(data + 0x108);
        switch (cmd & 3) {
            case 0:
                if (offset >= 0)
                    error = fs.readPath(first, offset, data + 0xc, count > kGpfsMaxData ? kGpfsMaxData : count, value);
                break;
            case 1:
                if (offset >= 0 && count <= kGpfsMaxData)
                    error = fs.writePath(first, offset, data + 0x110, count, get32(data + 0x10c) != 0, value);
                break;
            case 2:
                error = fs.remove(first);
                break;
            case 3:
                if (path(data + 0x104, second)) error = fs.rename(first, second);
                break;
        }
    }
    put32(data + 4, uint32_t(error));
    if (cmd == 0xc || (cmd <= 0xb && (cmd & 3) <= 1)) put32(data + 8, error ? 0 : value);
    if (error && cmd != 0xc) lastError = uint32_t(error);
    return true;
}

inline bool dispatchTime(uint8_t *data, uint32_t size, uint64_t sec, uint32_t nsec) {
    if (size < 16) return false;
    const bool ok = get32(data) == wire::kTimeCommand && sec <= UINT32_MAX && nsec < 1000000000;
    put32(data + 4, ok ? uint32_t(sec) : 0);
    put32(data + 8, ok ? nsec : 0);
    put32(data + 12, ok ? 0 : UINT32_MAX);
    return true;
}

} // namespace pianofp::listener
