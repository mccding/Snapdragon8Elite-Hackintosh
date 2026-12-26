// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../common/PianoIrq.h"
#include <string.h>

namespace pianofp {
namespace {

using namespace pianoirq::tlmm;
constexpr unsigned kResetGpio = 73, kIrqGpio = 85;
constexpr uint64_t kResetPa = kBase + kResetGpio * kStride;
constexpr uint64_t kIrqPa = kBase + kIrqGpio * kStride;
static_assert(kResetPa == 0x0f149000 && kIrqPa == 0x0f155000);
static_assert(!reserved(kResetGpio) && !reserved(kIrqGpio));

constexpr uint32_t kOutputEnable = 1u << 9, kOutputHigh = 1u << 1;
constexpr uint32_t kGpioConfigMask = 0x3ff, kPullDown = 1;
constexpr uint32_t kSupplyMillivolts = 3200, kSupplyMode = 3;

inline bool bootSeparator(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

inline unsigned fingerprintBootMode(const char *args) {
    constexpr char key[] = "piano-fingerprint=";
    while (args && *args) {
        while (bootSeparator(*args)) ++args;
        const char *end = args;
        while (*end && !bootSeparator(*end)) ++end;
        if (size_t(end - args) >= sizeof(key) && !memcmp(args, key, sizeof(key) - 1)) {
            unsigned mode = 0;
            for (const char *p = args + sizeof(key) - 1; p != end; ++p) {
                if (*p < '0' || *p > '9') return 0;
                const unsigned digit = unsigned(*p - '0');
                if (mode > (UINT32_MAX - digit) / 10) return 0;
                mode = mode * 10 + digit;
            }
            return mode;
        }
        args = end;
    }
    return 0;
}

// The backend supplies ordered MMIO reads/writes and a thread-context delay.
struct GoodixPins {
    uint32_t count = 0, level = 0;
    bool armed = false;

    template<class Io> void reset(Io &io, bool release) {
        const uint32_t old = io.readReset(kIo);
        io.writeReset(kIo, (old & ~kOutputHigh) | (release ? kOutputHigh : 0));
    }

    template<class Io> void disarm(Io &io) {
        io.writeIrq(kIntrCfg, io.readIrq(kIntrCfg) & ~kCfgEnable);
        io.writeIrq(kIntrStatus, 0);
        armed = false;
    }

    template<class Io> void configure(Io &io) {
        // Set the output latch low before switching GPIO73 to output.
        reset(io, false);
        io.writeReset(kCtl, (io.readReset(kCtl) & ~kGpioConfigMask) | kOutputEnable);
        io.writeIrq(kCtl, (io.readIrq(kCtl) & ~kGpioConfigMask) | kPullDown);
        io.writeIrq(kIntrCfg, intrCfg(io.readIrq(kIntrCfg), Trigger::rising, false));
        disarm(io);
        level = io.readIrq(kIo) & 1u;
    }

    template<class Io> void pulse(Io &io) {
        disarm(io);
        io.sleepMs(1);
        reset(io, false);
        io.sleepMs(10);
        reset(io, true);
        io.sleepMs(10);
    }

    template<class Io> void rearm(Io &io) {
        io.writeIrq(kIntrStatus, 0);
        // Raw status latches while masked. Keep the shared TLMM SPI quiet.
        io.writeIrq(kIntrCfg, intrCfg(io.readIrq(kIntrCfg), Trigger::rising, false));
        level = io.readIrq(kIo) & 1u;
        armed = true;
    }

    template<class Io> bool sample(Io &io) {
        const uint32_t previous = level;
        level = io.readIrq(kIo) & 1u;
        if (!armed || (!(io.readIrq(kIntrStatus) & 1u) && (previous || !level))) return false;
        disarm(io);
        ++count;
        return true;
    }
};

} // namespace
} // namespace pianofp
