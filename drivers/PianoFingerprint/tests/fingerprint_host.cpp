// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../PianoFingerprintGpio.h"
#include "../PianoFingerprintListeners.h"
#include "../PianoFingerprintMemory.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <vector>

namespace {

using namespace pianofp;
namespace w = pianofp::wire;
namespace fs = pianofp::listener;

constexpr uint32_t kTestImageBytes = 12u * 1024u * 1024u;
static_assert(canBorrowCdsp(Usage::TaImage, kTestImageBytes, 0, false));
static_assert(!canBorrowCdsp(Usage::TaImage, kTestImageBytes, 1, false));
static_assert(!canBorrowCdsp(Usage::TaImage, kTestImageBytes, 2, false));
static_assert(!canBorrowCdsp(Usage::TaImage, kTestImageBytes, 0, true));
static_assert(!canBorrowCdsp(Usage::TaImage, PIANO_CDSP_FW_BYTES + 4096, 0, false));
static_assert(!canBorrowCdsp(Usage::Shared, w::kInvokeBytes, 0, false));
static_assert(!canBorrowCdsp(Usage::Payload, PIANO_FP_PAYLOAD_MAX, 0, false));

static_assert(sizeof(PianoFpInfo) == 64);
static_assert(sizeof(PianoFpResetRequest) == 8 && sizeof(PianoFpIrqWaitRequest) == 8 && sizeof(PianoFpIrqStatus) == 16);
static_assert(sizeof(PianoFpQteeStatus) == 24);
static_assert(sizeof(PianoFpLoadRequest) == 16 && sizeof(PianoFpLoadResponse) == 32);
static_assert(sizeof(PianoFpSendRequestData) == 32 && sizeof(PianoFpSendResponse) == 96);
static_assert(sizeof(PianoFpStorageConfig) == 264 && offsetof(PianoFpStorageConfig, root) == 8);
static_assert(offsetof(PianoFpSendRequestData, command) == 24 && offsetof(PianoFpSendResponse, remaining) == 40);
static_assert(offsetof(PianoFpLoadResponse, controller) == 24 && offsetof(PianoFpInfo, irqCount) == 20);
static_assert(PianoFpGetInfo == 0 && PianoFpConfigureStorage == 8 && PianoFpSelectorCount == 9);

void testSmcRetry() {
    constexpr auto request = w::invoke(0x1000, 0x2000);
    const w::SmcResult scripted[] = {{1, 0, 0, 0, 11}, {2, 0, 7, 0, 0}, {-12, 0, 0, 0, 0}, {0, 3, 9, 0, 0}};
    const uint64_t functions[] = {w::kInvokeFn, 1, w::kWaitResumeFn, w::kWaitResumeFn};
    uint64_t now = 0;
    unsigned i = 0, drain = 0;
    const auto result = w::call(request, [&](const w::SmcArgs &current, uint64_t session) {
        assert(i < 4 && current.fn == functions[i] && session == (i == 1 ? 11u : 0u));
        assert(current.a == (i < 2 ? 0x1000u : 7u) && current.info == (i < 2 ? 0x224u : 1u));
        return scripted[i++];
    }, [&] { return now; }, [&](unsigned ms) { now += ms; }, [&] { ++drain; });
    assert(result.status == 0 && result.type == 3 && result.result == 9 && i == 4 && now == 2 && drain == 1);

    now = 0;
    i = 0;
    const auto timedOut = w::call(request, [&](const w::SmcArgs &, uint64_t) {
        ++i;
        return w::SmcResult{-12, 0, 0, 0, 0};
    }, [&] { return now; }, [&](unsigned ms) { now += ms; }, [] {});
    assert(timedOut.status == -12 && i == 1000);
}

void testWire() {
    constexpr auto bridge = w::bridgeCreate(0x12345000, 0xb25000);
    static_assert(bridge.fn == 0x42000c1e && bridge.info == 4 && bridge.a == 0x12345006 &&
                  bridge.b == bridge.a && bridge.c == 0xb25200 && bridge.d == 3);
    static_assert(w::bridgeDelete(42).fn == 0x42000c1d && w::bridgeDelete(42).a == 42);
    static_assert(w::invoke(0x1000, 0x2000).fn == 0x72000602 && w::invoke(0, 0).info == 0x224);
    static_assert(w::invoke(0, 0).b == 0x400000 && w::invoke(0, 0).d == 0x1000);
    static_assert(w::response(7).fn == 0x72000601 && w::response(7).info == 0x22 && w::response(7).a == 7);
    static_assert(w::sharedBytes(0xb24058) == 0xb25000 && w::goodixSpan(0xd134) == 0xd180);
    uint8_t msg[0x1000] = {};
    w::Buffer buffer;
    uint32_t out = 0;
    assert(w::pack(msg, sizeof(msg), w::registerLegacy(buffer, out)) == 0x38);
    const uint8_t cred[] = {0xa2, 0x01, 0x19, 0x03, 0xe8, 0x03, 0x6e, 'U','e','f','i','S','m','c','I','n','v','o','k','e',0};
    assert(w::get32(msg + 4) == 1 && w::get32(msg + 8) == 0x1001 && !memcmp(msg + 0x20, cred, sizeof(cred)));
    assert(w::pack(msg, sizeof(msg), w::open(8, w::kLoaderUid, buffer, out)) == 40);
    assert(w::get32(msg) == 8 && w::get32(msg + 32) == 0x7a);
    assert(w::pack(msg, sizeof(msg), w::ta(4, buffer, nullptr, out)) == 40);
    assert(w::get32(msg + 4) == 2 && w::get32(msg + 16) == 5 && !memcmp(msg + 32, "gfpia", 5));
    uint32_t image = 0x81000001;
    assert(w::pack(msg, sizeof(msg), w::ta(4, buffer, &image, out)) == 48);
    assert(w::get32(msg + 4) == 0 && w::get32(msg + 8) == 0x1101 && w::get32(msg + 20) == image);
    const uint32_t objects[] = {w::kGpfsCbo, image};
    assert(w::pack(msg, sizeof(msg), w::registerListener(5, w::kGpfsId, buffer, objects)) == 48);
    assert(w::get32(msg + 8) == 0x201 && w::get32(msg + 40) == 0x7000 && w::get32(msg + 20) == 0x80003002);

    w::GoodixCall goodix(7, 80000, 1016, 0xd134, image);
    const auto call = goodix.send(3);
    assert(w::pack(msg, sizeof(msg), call) == 0x1f8);
    assert(w::get32(msg) == 3 && w::get32(msg + 8) == 0x424);
    constexpr uint32_t offsets[] = {0x60, 0xe0, 0x120, 0x130, 0x138, 0x1b8};
    constexpr uint32_t sizes[] = {0x80, 0x40, 0x10, 4, 0x80, 0x40};
    for (unsigned i = 0; i != 6; ++i) {
        assert(w::get32(msg + 12 + i * 8) == offsets[i]);
        assert(w::get32(msg + 16 + i * 8) == sizes[i]);
    }
    assert(w::get32(msg + 0x60 + 8) == 7 && w::get32(msg + 0x60 + 12) == 1);
    assert(w::get64(msg + 0x60 + 16) == 80000 && w::get32(msg + 0x80) == 1016 && w::get32(msg + 0x84) == 0xd134);
    assert(w::get32(msg + 0x130) == 1 && w::get32(msg + 12 + 6 * 8) == image);
    w::put32(msg + 0x1b8, 1064);
    assert(w::unpack(msg, 0x1f8, call) && w::get32(goodix.response) == 1064 && goodix.lengths[1] == 0x40);
    w::put32(msg + 12 + 5 * 8, 16);
    assert(!w::unpack(msg, 0x1f8, call));
    assert(!w::pack(msg, 0x1f7, call));
    const w::Buffer enormous = {nullptr, nullptr, UINT32_MAX};
    assert(!w::pack(msg, sizeof(msg), {1, 0, {1, 0, 0, 0}, &enormous}));
    assert(!w::pack(msg, sizeof(msg), {1, 0, {15, 15, 3, 0}}));

    std::array<uint8_t, 120> elf = {};
    w::put32(elf.data(), 0x464c457f);
    w::put32(elf.data() + 4, 0x10102);
    w::put32(elf.data() + 16, 0xb70003);
    w::put32(elf.data() + 20, 1);
    w::put64(elf.data() + 32, 64);
    w::put32(elf.data() + 52, 0x380040);
    w::put32(elf.data() + 56, 1);
    assert(w::validTaImage(elf.data(), elf.size()) && !w::validTaImage(elf.data(), elf.size() - 1));
    w::put64(elf.data() + 32, UINT64_MAX);
    assert(!w::validTaImage(elf.data(), elf.size()));

    std::vector<uint8_t> model(PIANO_FP_PAYLOAD_MAX);
    w::put32(model.data() + 0x7d008, 2);
    w::put32(model.data() + 0x7d00c, 0x124ff4);
    w::put32(model.data() + 0x7d010, 1111);
    assert(w::validGoodixPayload(1113, model.data(), model.size()));
    w::put32(model.data() + 0x7d008, 3);
    assert(!w::validGoodixPayload(1113, model.data(), model.size()));
}

void testCallbacks() {
    uint8_t page[0x1000] = {};
    w::put32(page + 4, w::kFsCbo);
    w::put32(page + 12, 0x4020);
    w::put32(page + 16, 0x40);
    w::put32(page + 20, 0x20);
    w::put32(page + 24, 0x60);
    w::put32(page + 28, 4);
    memset(page + 0x20, 0x7f, 0x44);
    w::put32(page + 0x68, 0x10000);
    w::put32(page + 0x6c, w::kRelease);
    w::put32(page + 0x70, 2);
    w::put32(page + 0x74, 0x80001001);
    w::put32(page + 0x78, 0x81000001);
    w::Message m;
    assert(w::parse(page, sizeof(page), true, m) && m.end == 0x68);
    assert(w::listenerReply(m) && m.size(0) == 0 && m.size(1) == 4 && w::get32(m.buffer(1)) == 0);
    for (unsigned i = 2; i < 6; ++i) assert(w::get64(m.arg(i)) == 0);
    std::vector<uint32_t> releases;
    assert(w::asyncReleases(page, sizeof(page), m.end, [&](uint32_t id) { releases.push_back(id); }));
    assert((releases == std::vector<uint32_t>{0x80001001, 0x81000001}));
    assert(!w::asyncReleases(page, 0x78, m.end, [](uint32_t) {}));
    w::put32(page + 12, 0x10000 | 0x4020);
    assert(!w::parse(page, sizeof(page), true, m));
    w::put32(page + 12, 0x4020);
    w::put32(page + 24, 0xff8);
    w::put32(page + 28, 0x10);
    assert(!w::parse(page, sizeof(page), true, m));
    w::put32(page + 24, 0x48);
    w::put32(page + 28, 4);
    w::put32(page + 20, 0x20);
    assert(!w::parse(page, sizeof(page), true, m)); // overlap
    w::mappingInfo(page, 0xabcdef000, 0xb25000);
    assert(w::get64(page) == 0xabcdef000 && w::get64(page + 8) == 0xb25000 && w::get32(page + 16) == 6);
}

void testPaths() {
    fs::Path out;
    const char *const valid[] = {"/data/vendor_de/0/fpdata/gf_calibration.so", "persist/data/fingerprint_version"};
    for (auto *s : valid) {
        uint8_t path[256] = {};
        memcpy(path, s, strlen(s));
        assert(fs::path(path, out) && !strcmp(out.bytes, s + (*s == '/')));
    }
    const char *const invalid[] = {"", "/", "//file", "abc//x", "path/.", "path/abc/../x", "../x", "dir/",
                                  "dir/a:b", "ab\\cd", "ab<c", "ab?cd", "ab|cd", "a\n", "\x7f", "/./x"};
    for (auto *s : invalid) {
        uint8_t path[256] = {};
        memcpy(path, s, strlen(s));
        assert(!fs::path(path, out));
    }
    uint8_t full[256];
    memset(full, 'x', sizeof(full));
    assert(!fs::path(full, out));
    full[255] = 0;
    assert(fs::path(full, out) && strlen(out.bytes) == 255);
    char root[256] = {};
    char normalized[256];
    assert(fs::storageRoot(root, normalized) && !strcmp(normalized, PIANO_FP_STORAGE_DEFAULT));
    strcpy(root, PIANO_FP_STORAGE_BASE "unit/custom");
    assert(fs::storageRoot(root, normalized) && !strcmp(normalized, root));
    strcpy(root, PIANO_FP_STORAGE_BASE "../elsewhere");
    assert(!fs::storageRoot(root, normalized));
    strcpy(root, "/private/var/piano/fingerprint-sibling/store");
    assert(!fs::storageRoot(root, normalized));
}

struct MockStorage {
    uint32_t count = 0, calls = 0;
    int32_t offset = 0;
    bool backup = false;

    int open(const fs::Path &p, uint32_t flags, uint32_t &fd) {
        assert(!strcmp(p.bytes, "a/b") && flags == 0xc2);
        ++calls; fd = 1; return 0;
    }
    int read(uint32_t fd, uint8_t *p, uint32_t n, uint32_t &done) {
        ++calls;
        if (fd != 1) return 9;
        if (n) p[0] = 0xab;
        done = n ? 1 : 0;
        return 0;
    }
    int write(uint32_t fd, const uint8_t *p, uint32_t n, uint32_t &done) {
        assert(fd == 1 && n == 4 && p[0] == 0x42);
        ++calls; done = n; return 0;
    }
    int close(uint32_t fd) { ++calls; return fd == 1 ? 0 : 9; }
    int seek(uint32_t fd, int32_t off, uint32_t whence, uint32_t &pos) {
        assert(fd == 1 && off == -10 && whence == 2);
        ++calls; pos = 100; return 0;
    }
    int remove(const fs::Path &p) { assert(!strcmp(p.bytes, "a/b")); ++calls; return 2; }
    int rename(const fs::Path &a, const fs::Path &b) {
        assert(!strcmp(a.bytes, "a/b") && !strcmp(b.bytes, "c"));
        ++calls; return 0;
    }
    int stat(uint32_t fd, fs::Stat &s) {
        assert(fd == 1);
        ++calls; s = {0x123012345678, 8192, 16, 0100600, 1, 2, 3, 4, 5, 6, 7}; return 0;
    }
    int flush(uint32_t fd) { ++calls; return fd == 1 ? 0 : 9; }
    int readPath(const fs::Path &p, int32_t off, uint8_t *data, uint32_t n, uint32_t &done) {
        assert(!strcmp(p.bytes, "a/b"));
        ++calls; count = n; offset = off; data[0] = 0x12; done = 1; return 0;
    }
    int writePath(const fs::Path &p, int32_t off, const uint8_t *data, uint32_t n, bool save, uint32_t &done) {
        assert(!strcmp(p.bytes, "a/b") && data[0] == 0x34);
        ++calls; count = n; offset = off; backup = save; done = n; return 0;
    }
};

void testFs() {
    uint8_t data[w::kFsBytes] = {};
    MockStorage fs;
    uint32_t error = 0;
    auto dispatch = [&] { assert(listener::dispatchFs(data, sizeof(data), fs, error)); };
    auto command = [&](uint32_t cmd, uint32_t arg = 1) { memset(data, 0, sizeof(data)); w::put32(data, cmd); w::put32(data + 4, arg); };
    command(listener::kOpen);
    memcpy(data + 4, "/a/b", 5);
    w::put32(data + 0x104, 0xc2);
    dispatch();
    assert(w::get32(data + 4) == 1 && fs.calls == 1);
    command(listener::kOpen);
    memcpy(data + 4, "a/b", 4);
    w::put32(data + 0x104, 3);
    dispatch();
    assert(w::get32(data + 4) == UINT32_MAX && fs.calls == 1 && error == 22);
    command(listener::kRead);
    w::put32(data + 8, 1024);
    dispatch();
    assert(data[4] == 0xab && w::get32(data + 0x4e24) == 1);
    command(listener::kRead, 99);
    dispatch();
    assert(w::get32(data + 0x4e24) == UINT32_MAX && error == 9);
    command(listener::kWrite);
    data[8] = 0x42;
    w::put32(data + 0x4e28, 4);
    dispatch();
    assert(w::get32(data + 4) == 4);
    command(listener::kSeek);
    w::put32(data + 8, uint32_t(-10));
    w::put32(data + 12, 2);
    dispatch();
    assert(w::get32(data + 4) == 100);
    command(listener::kFstat);
    dispatch();
    assert(w::get32(data + 0x10) == 0x12345678 && w::get64(data + 0x5c) == 0x123012345678);
    assert(w::get64(data + 0x30) == 8192 && w::get64(data + 0x3c) == 16 && w::get32(data + 0x64) == 0);
    command(listener::kFlush);
    dispatch();
    assert(w::get32(data + 4) == 0);
    command(listener::kClose);
    dispatch();
    assert(w::get32(data + 4) == 0);
    command(listener::kRemove);
    memcpy(data + 4, "a/b", 4);
    dispatch();
    assert(error == 2 && w::get32(data + 4) == UINT32_MAX);
    command(listener::kRename);
    memcpy(data + 4, "a/b", 4);
    memcpy(data + 0x104, "c", 2);
    dispatch();
    assert(w::get32(data + 4) == 0);
    command(listener::kError);
    dispatch();
    assert(w::get32(data + 4) == 2);
    command(0x220);
    dispatch();
    assert(error == 38 && w::get32(data + 4) == UINT32_MAX);
    assert(!listener::dispatchFs(data, sizeof(data) - 1, fs, error));
}

void testGpfsAndTime() {
    std::vector<uint8_t> data(w::kGpfsBytes);
    MockStorage fs;
    uint32_t error = 0;
    for (unsigned cmd = 0; cmd <= 0xe; ++cmd) {
        memset(data.data(), 0, 0x114);
        auto *p = data.data();
        w::put32(p, cmd);
        memcpy(p + 4, "/a/b", 5);
        w::put32(p + 0x104, 7);
        w::put32(p + 0x108, cmd % 4 == 1 ? 4 : UINT32_MAX);
        w::put32(p + 0x10c, 1);
        p[0x110] = 0x34;
        if (cmd % 4 == 3) memcpy(p + 0x104, "c", 2);
        assert(listener::dispatchGpfs(p, data.size(), fs, error));
        if (cmd >= 0xc) assert(w::get32(p + 4) == (cmd == 0xc ? 2u : 22u));
        else if (cmd % 4 == 0) assert(fs.count == listener::kGpfsMaxData && fs.offset == 7 && p[0xc] == 0x12);
        else if (cmd % 4 == 1) assert(fs.count == 4 && fs.backup && w::get32(p + 8) == 4);
        else if (cmd % 4 == 2) assert(w::get32(p + 4) == 2);
        else assert(w::get32(p + 4) == 0);
    }
    assert(fs.calls == 12);
    auto *p = data.data();
    w::put32(p, 1);
    memcpy(p + 4, "a/b", 4);
    w::put32(p + 0x104, 1);
    w::put32(p + 0x108, listener::kGpfsMaxData + 1);
    assert(listener::dispatchGpfs(p, data.size(), fs, error) && fs.calls == 12 && error == 22);
    w::put32(p, 0);
    memcpy(p + 4, "a/b", 4);
    w::put32(p + 0x104, UINT32_MAX);
    assert(listener::dispatchGpfs(p, data.size(), fs, error) && fs.calls == 12 && error == 22);
    assert(!listener::dispatchGpfs(p, data.size() - 1, fs, error));
    w::put32(p, w::kTimeCommand);
    assert(listener::dispatchTime(p, 16, 1000, 1234));
    assert(w::get32(p + 4) == 1000 && w::get32(p + 8) == 1234 && w::get32(p + 12) == 0);
    assert(listener::dispatchTime(p, 16, UINT64_MAX, 0) && w::get32(p + 12) == UINT32_MAX);
    assert(!listener::dispatchTime(p, 15, 5, 0));
}

struct MockPins {
    std::array<uint32_t, 4> reset = {0xfc0000ff, 3, 0, 0};
    std::array<uint32_t, 4> irq = {0xf80003ff, 0, 0xf00ff, 1};
    std::vector<std::array<uint32_t, 3>> writes;
    uint32_t readReset(uint32_t reg) const { return reset[reg / 4]; }
    uint32_t readIrq(uint32_t reg) const { return irq[reg / 4]; }
    void writeReset(uint32_t reg, uint32_t value) { reset[reg / 4] = value; writes.push_back({0, reg, value}); }
    void writeIrq(uint32_t reg, uint32_t value) { irq[reg / 4] = value; writes.push_back({1, reg, value}); }
    void sleepMs(uint32_t ms) { writes.push_back({2, 0, ms}); }
};

void testGpio() {
    assert(fingerprintBootMode(nullptr) == 0 && fingerprintBootMode("piano-fingerprint") == 0);
    assert(fingerprintBootMode("not-piano-fingerprint=1 piano-fingerprint=0") == 0);
    assert(fingerprintBootMode("piano-fingerprint=-1") == 0 && fingerprintBootMode("piano-fingerprint=4294967296") == 0);
    assert(fingerprintBootMode("piano-fingerprint=1verbose") == 0 && fingerprintBootMode("piano-fingerprint=") == 0);
    assert(fingerprintBootMode("-v  piano-fingerprint=2\tpiano-sleep=1") == 2);
    assert(fingerprintBootMode("piano-fingerprint=1") == 1 && fingerprintBootMode("piano-fingerprint=3") == 3);
    GoodixPins pins;
    MockPins io;
    pins.configure(io);
    assert(io.writes[0][0] == 0 && io.writes[0][1] == 4 && io.writes[0][2] == 1);
    assert(io.reset[0] == 0xfc000200 && io.irq[0] == 0xf8000001);
    assert(io.irq[2] == intrCfg(0xf00ff, Trigger::rising, false) && io.irq[3] == 0);
    io.writes.clear();
    pins.pulse(io);
    assert((io.writes == std::vector<std::array<uint32_t, 3>>{
        {1, 8, io.irq[2]}, {1, 12, 0}, {2, 0, 1}, {0, 4, 1}, {2, 0, 10}, {0, 4, 3}, {2, 0, 10}}));

    io.writes.clear();
    pins.rearm(io);
    assert((io.writes == std::vector<std::array<uint32_t, 3>>{{1, 12, 0}, {1, 8, io.irq[2]}}));
    assert(pins.armed && !pins.sample(io));
    io.irq[3] = 1; // a short pulse ends before the poll
    assert(pins.sample(io) && !pins.armed && pins.count == 1 && io.irq[3] == 0);
    io.irq[1] = 1;
    pins.rearm(io);
    assert(pins.level == 1 && !pins.sample(io)); // a high line at rearm is reported once via readback
    io.irq[1] = 0;
    assert(!pins.sample(io));
    io.irq[1] = 1;
    assert(pins.sample(io) && pins.count == 2 && !(io.irq[2] & kCfgEnable));
}

} // namespace

int main() {
    testSmcRetry();
    testWire();
    testCallbacks();
    testPaths();
    testFs();
    testGpfsAndTime();
    testGpio();
    puts("PianoFingerprint host tests: PASS (wire, callbacks, storage paths, FS/GPFS/Time, GPIO, ABI)");
}
