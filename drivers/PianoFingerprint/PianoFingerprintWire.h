// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "PianoFingerprintAbi.h"

namespace pianofp::wire {

constexpr uint32_t kInvokeBytes = 0x400000, kCallbackBytes = 0x1000;
constexpr uint32_t kFsBytes = 0x5000, kGpfsBytes = 0x7e000, kTimeBytes = 0x5000;
constexpr uint32_t kRoot = 1, kPrimordial = 0x80000000;
constexpr uint32_t kRetain = 0xfffe, kRelease = 0xffff;
constexpr uint32_t kFsId = 0xa, kGpfsId = 0x7000, kTimeId = 0xb;
constexpr uint32_t kFsCbo = 0x80003001, kGpfsCbo = 0x80003002, kTimeCbo = 0x80003004;
constexpr uint32_t kLoaderUid = 0x7a, kListenerUid = 0x57;
constexpr uint32_t kRegisterLegacy = 1, kOpen = 0, kRegisterListener = 0;
constexpr uint32_t kLookup = 2, kLoadFromRegion = 0, kSend = 0;
constexpr uint32_t kCallbackPending = 3, kPermissions = 6;
constexpr uint32_t kInvokeFn = 0x72000602, kResponseFn = 0x72000601;
constexpr uint32_t kWaitResumeFn = 0x42002402, kWaitContextFn = 0xc2002403;
constexpr uint32_t kTimeCommand = 0x302;
constexpr int32_t kInvalid = 2, kUnavailable = -93;
constexpr unsigned kMaxArgs = 32;
constexpr char kTaName[] = "gfpia";
constexpr uint8_t kLegacyCredential[] = {
    0xa2, 1, 0x19, 3, 0xe8, 3, 0x6e, 'U', 'e', 'f', 'i', 'S', 'm', 'c', 'I', 'n', 'v', 'o', 'k', 'e', 0
};

inline uint32_t get32(const void *in) {
    const auto *p = static_cast<const uint8_t *>(in);
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
inline uint64_t get64(const void *in) {
    const auto *p = static_cast<const uint8_t *>(in);
    return get32(p) | uint64_t(get32(p + 4)) << 32;
}
inline void put32(void *out, uint32_t v) {
    auto *p = static_cast<uint8_t *>(out);
    for (unsigned i = 0; i != 4; ++i) p[i] = uint8_t(v >> (i * 8));
}
inline void put64(void *out, uint64_t v) {
    auto *p = static_cast<uint8_t *>(out);
    put32(p, uint32_t(v));
    put32(p + 4, uint32_t(v >> 32));
}

inline void wipe(void *out, uint32_t n) {
    auto *p = static_cast<volatile uint8_t *>(out);
    while (n--) *p++ = 0;
}
template<class Byte> inline const Byte *terminator(const Byte *p, size_t limit) {
    for (size_t i = 0; i < limit; ++i) if (!p[i]) return p + i;
    return nullptr;
}

struct SmcArgs { uint64_t fn, info, a, b, c, d; };
struct SmcResult { int64_t status; uint64_t type, result, x3, session; };
constexpr SmcArgs invoke(uint64_t in, uint64_t out) { return {kInvokeFn, 0x224, in, kInvokeBytes, out, kCallbackBytes}; }
constexpr SmcArgs response(uint64_t out) { return {kResponseFn, 0x22, out, kCallbackBytes, 0, 0}; }
constexpr SmcArgs bridgeCreate(uint64_t pa, uint32_t bytes) {
    return {0x42000c1e, 4, pa | kPermissions, pa | kPermissions, bytes | 0x200u, 3};
}
constexpr SmcArgs bridgeDelete(uint64_t handle) { return {0x42000c1d, 1, handle, 0, 0, 0}; }

// The adapter supplies the actual SMC, monotonic time and sleep. Retrying
// BUSY after a WAITQ resume keeps using the same secure continuation.
template<class Invoke, class Now, class Sleep, class Drain>
SmcResult call(const SmcArgs &request, Invoke invoke, Now now, Sleep sleep, Drain drain) {
    SmcArgs active = request;
    const uint64_t start = now();
    SmcResult result = {};
    bool waiting = false;
    for (unsigned retry = 0; retry != 1000; ++retry) {
        result = invoke(active, 0);
        SmcArgs resume = active;
        resume.fn = 1;
        for (unsigned n = 0; result.status == 1 && n < 100000 && now() - start < 5000; ++n)
            result = invoke(resume, result.session);
        if ((result.status != 2 && result.status != -12) || now() - start >= 5000) break;
        sleep(1);
        if (result.status == 2) {
            waiting = true;
            drain();
            active = {kWaitResumeFn, 1, result.result, 0, 0, 0};
        }
    }
    if (waiting && result.status == -12) result.status = 2;
    return result;
}

constexpr uint32_t align8(uint32_t n) { return (n + 7u) & ~7u; }
constexpr uint32_t sharedBytes(uint32_t n) { return (n + 0xfffu) & ~0xfffu; }
constexpr uint32_t goodixSpan(uint32_t n) { return (n + 0x6fu) & ~0x3fu; }
constexpr bool fits(uint32_t offset, uint32_t size, uint32_t cap) {
    return offset <= cap && size <= cap - offset;
}

struct Counts {
    unsigned ib, ob, io, oo;
    constexpr unsigned buffers() const { return ib + ob; }
    constexpr unsigned total() const { return ib + ob + io + oo; }
    constexpr bool valid() const { return ib <= 15 && ob <= 15 && io <= 15 && oo <= 15 && total() <= kMaxArgs; }
    constexpr uint32_t word() const { return ib | (ob << 4) | (io << 8) | (oo << 12); }
    static constexpr Counts decode(uint32_t w) { return {w & 15, (w >> 4) & 15, (w >> 8) & 15, (w >> 12) & 15}; }
};

struct Buffer { const void *in; void *out; uint32_t size; };
struct Call {
    uint32_t object, op;
    Counts counts;
    const Buffer *buffers = nullptr;
    const uint32_t *inObjects = nullptr;
    uint32_t *outObjects = nullptr;
    uint32_t *outLengths = nullptr;
};

// The same parser handles direct invocations and callback envelopes. Callback
// end is based on the incoming capacities so async records stay discoverable
// after the host shrinks one of the output buffers.
struct Message {
    uint8_t *data = nullptr;
    uint32_t header = 0, end = 0;
    uint32_t object = 0, op = 0;
    Counts counts = {};

    uint8_t *arg(unsigned i) const { return data + header + 8 * i; }
    uint32_t offset(unsigned i) const { return get32(arg(i)); }
    uint32_t size(unsigned i) const { return get32(arg(i) + 4); }
    uint8_t *buffer(unsigned i) const { return data + offset(i); }
    void setSize(unsigned i, uint32_t n) const { put32(arg(i) + 4, n); }
    uint32_t inObject(unsigned i) const { return offset(counts.buffers() + i); }
    void setOutObject(unsigned i, uint32_t id) const {
        put64(arg(counts.buffers() + counts.io + i), id);
    }
};

inline bool parse(uint8_t *data, uint32_t cap, bool callback, Message &msg) {
    const uint32_t prefix = callback ? 4u : 0u, header = prefix + 12u;
    if (cap < header || cap > kInvokeBytes) return false;
    const uint32_t word = get32(data + prefix + 8);
    const Counts counts = Counts::decode(word);
    if ((word >> 16) || !counts.valid()) return false;
    const uint32_t start = align8(header + 8u * counts.total());
    if (start > cap) return false;
    msg = {data, header, start, get32(data + prefix), get32(data + prefix + 4), counts};
    for (unsigned i = 0; i < counts.buffers(); ++i) {
        const uint32_t off = msg.offset(i), size = msg.size(i);
        // A peer may canonicalize a zero-sized buffer to {0, 0}.
        if (off == 0 && size == 0) continue;
        if (off < start || off % 8 || !fits(off, size, cap)) return false;
        for (unsigned j = 0; size && j < i; ++j) {
            const uint32_t prev = msg.offset(j), prevSize = msg.size(j);
            if (prevSize && off < prev + prevSize && prev < off + size) return false;
        }
        const uint32_t end = align8(off + size);
        if (end > cap) return false;
        if (end > msg.end) msg.end = end;
    }
    return true;
}

inline uint32_t pack(uint8_t *data, uint32_t cap, const Call &call) {
    const Counts c = call.counts;
    if (!c.valid() || cap > kInvokeBytes) return 0;
    const uint32_t start = align8(12u + 8u * c.total());
    uint32_t end = start;
    if (start > cap) return 0;
    for (unsigned i = 0; i < c.buffers(); ++i) {
        if (call.buffers[i].size > cap || !fits(end, align8(call.buffers[i].size), cap)) return 0;
        end += align8(call.buffers[i].size);
    }
    memset(data, 0, end);
    put32(data, call.object);
    put32(data + 4, call.op);
    put32(data + 8, c.word());
    uint32_t off = start;
    for (unsigned i = 0; i < c.buffers(); ++i) {
        const auto &b = call.buffers[i];
        put32(data + 12 + 8 * i, off);
        put32(data + 16 + 8 * i, b.size);
        if (i < c.ib && b.in && b.size) memcpy(data + off, b.in, b.size);
        off += align8(b.size);
    }
    for (unsigned i = 0; i < c.io; ++i) put32(data + 12 + 8 * (c.buffers() + i), call.inObjects[i]);
    return end;
}

inline bool unpack(uint8_t *data, uint32_t cap, const Call &call) {
    Message m;
    if (!parse(data, cap, false, m) || m.counts.word() != call.counts.word()) return false;
    const Counts c = m.counts;
    for (unsigned i = c.ib; i < c.buffers(); ++i)
        if (m.size(i) > call.buffers[i].size) return false;
    for (unsigned i = c.ib; i < c.buffers(); ++i) {
        const auto &b = call.buffers[i];
        if (m.size(i) && b.out) memcpy(b.out, m.buffer(i), m.size(i));
        if (call.outLengths) call.outLengths[i - c.ib] = m.size(i);
    }
    for (unsigned i = 0; i < c.oo; ++i) call.outObjects[i] = m.offset(c.buffers() + c.io + i);
    return true;
}

template<class Release> bool asyncReleases(const uint8_t *data, uint32_t cap, uint32_t start, Release release) {
    while (fits(start, 4, cap)) {
        const uint32_t version = get32(data + start);
        if (version == 0) return true;
        if ((version >> 16) != 1 || !fits(start, 12, cap) || get32(data + start + 4) != kRelease) return false;
        const uint32_t count = get32(data + start + 8);
        if (count > (cap - start - 12) / 4 || !fits(start, align8(12 + 4 * count), cap)) return false;
        for (uint32_t i = 0; i < count; ++i) release(get32(data + start + 12 + 4 * i));
        start += align8(12 + 4 * count);
    }
    return start == cap;
}

inline bool listenerReply(const Message &m) {
    if (m.counts.word() != 0x4020 || m.size(1) < 4) return false;
    m.setSize(0, 0);
    m.setSize(1, 4);
    put32(m.buffer(1), 0);
    for (unsigned i = 0; i != 4; ++i) m.setOutObject(i, 0);
    return true;
}

inline void mappingInfo(void *out, uint64_t pa, uint64_t bytes) {
    auto *p = static_cast<uint8_t *>(out);
    put64(p, pa);
    put64(p + 8, bytes);
    put32(p + 16, kPermissions);
}

constexpr uint32_t kGoodixRequestBytes = 0x80, kGoodixResponseBytes = 0x40;
inline void goodixHeader(uint8_t *out, uint32_t seq, uint64_t ms, uint32_t command, uint32_t bytes) {
    memset(out, 0, kGoodixRequestBytes);
    put32(out + 8, seq);
    put32(out + 0xc, 1);
    put64(out + 0x10, ms);
    put32(out + 0x20, command);
    put32(out + 0x24, bytes);
}

constexpr uint32_t goodixPayloadSize(uint32_t command) {
    constexpr uint32_t sizes[] = {
        0x280, 0x168, 0, 0, 0, 0x74, 0x78, 0xbc, 0x6c, 0x6c,
        0x80, 0x78, 0x78, 0xcc, 0x270, 0xc0, 0xd134, 0x6c, 0x6c
    };
    if (command >= 1000 && command < 1000 + sizeof(sizes) / sizeof(*sizes)) return sizes[command - 1000];
    return command == 1113 ? PIANO_FP_PAYLOAD_MAX : 0;
}

inline bool validGoodixPayload(uint32_t command, const uint8_t *p, uint32_t bytes) {
    if (!bytes || goodixPayloadSize(command) != bytes) return false;
    if (command == 1014) return terminator(p + 0x70, bytes - 0x70) != nullptr;
    if (command == 1113)
        return get32(p + 0x7d008) <= 2 && get32(p + 0x7d00c) == 0x124ff4 && get32(p + 0x7d010) == 1111;
    return true;
}

inline bool validTaImage(const uint8_t *p, uint32_t n) {
    if (n < 64 || n > PIANO_FP_IMAGE_MAX || get32(p) != 0x464c457f ||
        p[4] != 2 || p[5] != 1 || p[6] != 1 || get32(p + 16) != 0x00b70003 ||
        get32(p + 20) != 1) return false;
    const uint32_t sizes = get32(p + 52);
    const uint32_t phnum = get32(p + 56) & 0xffff;
    const uint64_t phoff = get64(p + 32);
    return sizes == 0x00380040 && phnum && phoff >= 64 && phoff <= n && phnum <= (n - phoff) / 56;
}

inline Call registerLegacy(Buffer &b, uint32_t &object) {
    b = {kLegacyCredential, nullptr, sizeof(kLegacyCredential)};
    return {kRoot, kRegisterLegacy, {1, 0, 0, 1}, &b, nullptr, &object};
}
inline Call open(uint32_t env, const uint32_t &uid, Buffer &b, uint32_t &object) {
    b = {&uid, nullptr, 4};
    return {env, kOpen, {1, 0, 0, 1}, &b, nullptr, &object};
}
inline Call registerListener(uint32_t reg, const uint32_t &id, Buffer &b, const uint32_t (&objects)[2]) {
    b = {&id, nullptr, 4};
    return {reg, kRegisterListener, {1, 0, 2, 0}, &b, objects};
}
inline Call ta(uint32_t loader, Buffer &b, const uint32_t *image, uint32_t &object) {
    b = {kTaName, nullptr, sizeof(kTaName) - 1};
    return {loader, image ? kLoadFromRegion : kLookup, {1, 0, image ? 1u : 0u, 1}, &b, image, &object};
}

struct GoodixCall {
    uint8_t request[kGoodixRequestBytes];
    uint8_t response[kGoodixResponseBytes] = {};
    uint8_t auxiliary[16] = {};
    uint32_t is64 = 1;
    uint32_t objects[4];
    uint32_t lengths[2] = {};
    Buffer buffers[6];

    GoodixCall(uint32_t seq, uint64_t ms, uint32_t command, uint32_t bytes, uint32_t memory)
        : objects{memory, 0, 0, 0},
          buffers{{request, nullptr, sizeof(request)}, {nullptr, nullptr, sizeof(response)},
                  {auxiliary, nullptr, sizeof(auxiliary)}, {&is64, nullptr, 4},
                  {nullptr, nullptr, sizeof(request)}, {nullptr, response, sizeof(response)}} {
        goodixHeader(request, seq, ms, command, bytes);
    }

    Call send(uint32_t controller) { return {controller, kSend, {4, 2, 4, 0}, buffers, objects, nullptr, lengths}; }
};

} // namespace pianofp::wire
