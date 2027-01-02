// SPDX-License-Identifier: BSD-2-Clause-Patent
// System & thermal metrics collector for PianoStatus (Xiaomi Pad 8 Pro / SM8750).
#import "SystemMetrics.h"
#import "StatusFormat.h"
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>

static NSString *const kProfilePath = @"/private/var/db/piano-userland/perf-tune/profile";

enum { kPianoMaxTrackedIfs = 24 };

typedef struct {
    uint16_t index;
    char name[16];
    uint64_t ibytes;
    uint64_t obytes;
} PianoIfCounter;

static BOOL readSysctlU64(const char *name, uint64_t *out) {
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0) == 0 && sz == sizeof(*out);
}

static BOOL readSysctlInt(const char *name, int *out) {
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0) == 0 && sz == sizeof(*out);
}

static BOOL readSysctlStr(const char *name, char *buf, size_t cap) {
    if (!buf || cap == 0) return NO;
    size_t sz = cap - 1;
    if (sysctlbyname(name, buf, &sz, NULL, 0) != 0) {
        buf[0] = '\0';
        return NO;
    }
    buf[sz < cap ? sz : cap - 1] = '\0';
    return buf[0] != '\0';
}

static BOOL parseIntAfter(const char *s, const char *key, int *out) {
    const char *p = strstr(s, key);
    if (!p) return NO;
    p += strlen(key);
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) return NO;
    *out = (int)v;
    return YES;
}

static BOOL cfReadInt64(CFDictionaryRef dict, CFStringRef key, int64_t *out) {
    if (!dict) return NO;
    CFTypeRef v = CFDictionaryGetValue(dict, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return NO;
    return CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, out) ? YES : NO;
}

static BOOL cfReadBool(CFTypeRef v, BOOL *out) {
    if (!v) return NO;
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
        *out = CFBooleanGetValue((CFBooleanRef)v) ? YES : NO;
        return YES;
    }
    if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        int64_t n = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n)) {
            *out = n != 0;
            return YES;
        }
    }
    return NO;
}

static BOOL regReadInt64(io_service_t svc, CFStringRef key, int64_t *out) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!v) return NO;
    BOOL ok = NO;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        ok = CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, out) ? YES : NO;
    }
    CFRelease(v);
    return ok;
}

static BOOL regReadBool(io_service_t svc, CFStringRef key, BOOL *out) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!v) return NO;
    BOOL ok = cfReadBool(v, out);
    CFRelease(v);
    return ok;
}

static int64_t signExtend32IfNeeded(int64_t v) {
    if (v > (int64_t)INT32_MAX && v <= (int64_t)UINT32_MAX) {
        return (int64_t)(int32_t)(uint32_t)v;
    }
    return v;
}

static NSDictionary *copyServiceProps(io_service_t svc) {
    if (!svc) return nil;
    CFMutableDictionaryRef props = NULL;
    if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) != KERN_SUCCESS || !props) {
        return nil;
    }
    return CFBridgingRelease(props);
}

@implementation PianoMetricsCollector {
    host_t _host;
    vm_size_t _pageSize;
    uint64_t _totalMemBytes;

    BOOL _havePrevCpu;
    uint64_t _prevUser;
    uint64_t _prevNice;
    uint64_t _prevSys;
    uint64_t _prevIdle;
    PianoCpuSample _lastCpuSample;

    uint8_t *_netBuf;
    size_t _netBufCap;
    BOOL _haveNetSample;
    uint64_t _prevNetNs;
    uint64_t _cumulativeRx;
    uint64_t _cumulativeTx;
    unsigned _prevIfCount;
    PianoIfCounter _prevIfs[kPianoMaxTrackedIfs];
    PianoNetSample _lastNetSample;
    char _wifiBsdName[16];

    io_service_t _battery;
    io_service_t _pianoPower;
    io_service_t _thermal;
    io_service_t _dpu;
    io_service_t _backlight;
}

- (instancetype)init {
    self = [super init];
    if (!self) return nil;
    _host = mach_host_self();
    _pageSize = 4096;
    (void)host_page_size(_host, &_pageSize);
    (void)readSysctlU64("hw.memsize", &_totalMemBytes);
    _battery = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    _pianoPower = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPower"));
    _thermal = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoThermal"));
    _dpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoDpu"));
    _backlight = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleARMBacklight"));
    [self resolveWifiInterfaceName];
    return self;
}

- (void)dealloc {
    if (_battery) IOObjectRelease(_battery);
    if (_pianoPower) IOObjectRelease(_pianoPower);
    if (_thermal) IOObjectRelease(_thermal);
    if (_dpu) IOObjectRelease(_dpu);
    if (_backlight) IOObjectRelease(_backlight);
    if (_host) mach_port_deallocate(mach_task_self(), _host);
    free(_netBuf);
}

+ (BOOL)applyChargeConfigEnabled:(BOOL)enabled
                            stop:(uint32_t)stop
                          resume:(uint32_t)resume
                            mode:(uint32_t)mode
                  inhibitSeconds:(uint32_t)inhibitSec
                            save:(BOOL)save
                           error:(NSString **)errorOut {
    // Primary path: write the 6-key ConfigRevision handshake directly to PianoPower
    // via IORegistryEntrySetCFProperties (works out of the box with no sudo helper).
    BOOL directOk = NO;
    io_service_t pwr = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPower"));
    if (pwr) {
        int64_t revision = -1;
        int64_t currentMode = (int64_t)mode;
        CFTypeRef stRef = IORegistryEntryCreateCFProperty(pwr, CFSTR("PianoCharge"), kCFAllocatorDefault, 0);
        if (stRef) {
            if (CFGetTypeID(stRef) == CFDictionaryGetTypeID()) {
                cfReadInt64((CFDictionaryRef)stRef, CFSTR("ConfigRevision"), &revision);
                if (mode > 2u) {
                    int64_t m = -1;
                    if (cfReadInt64((CFDictionaryRef)stRef, CFSTR("Mode"), &m) && m >= 0 && m <= 2) {
                        currentMode = m;
                    } else {
                        currentMode = 2;
                    }
                }
            }
            CFRelease(stRef);
        }
        if (revision >= 0) {
            NSDictionary *props = @{
                @"ChargeLimitEnabled": @(enabled ? 1 : 0),
                @"ChargeLimitStop": @(stop),
                @"ChargeLimitResume": @(resume),
                @"ChargeMode": @((unsigned)currentMode),
                @"ChargeTestInhibitSeconds": @(inhibitSec),
                @"ChargeConfigRevision": @(revision),
            };
            kern_return_t kr = IORegistryEntrySetCFProperties(pwr, (__bridge CFDictionaryRef)props);
            directOk = (kr == KERN_SUCCESS);
        }
        IOObjectRelease(pwr);
    }

    // Optional persistence / fallback via piano-charge-config when installed.
    static const char *const kChargeHelper = "/usr/local/bin/piano-charge-config";
    if (access(kChargeHelper, X_OK) != 0) {
        if (!directOk && errorOut) {
            *errorOut = @"PianoPower service unavailable or rejected ChargeConfig update";
        }
        return directOk;
    }
    if (directOk && !save) {
        return YES;
    }

    NSMutableArray<NSString *> *args = [NSMutableArray arrayWithObjects:
        @"-n", @"/usr/local/bin/piano-charge-config", nil];
    if (save) [args addObject:@"--save"];
    [args addObject:enabled ? @"1" : @"0"];
    [args addObject:[NSString stringWithFormat:@"%u", stop]];
    [args addObject:[NSString stringWithFormat:@"%u", resume]];
    [args addObject:[NSString stringWithFormat:@"%u", mode]];
    if (!save && inhibitSec > 0) {
        [args addObject:[NSString stringWithFormat:@"%u", inhibitSec]];
    }
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/sudo"];
    task.arguments = args;
    NSPipe *errPipe = [NSPipe pipe];
    task.standardError = errPipe;
    task.standardOutput = [NSPipe pipe];
    NSError *launchErr = nil;
    if (![task launchAndReturnError:&launchErr]) {
        if (!directOk && errorOut) *errorOut = launchErr.localizedDescription ?: @"无法执行 piano-charge-config";
        return directOk;
    }
    [task waitUntilExit];
    if (task.terminationStatus != 0) {
        if (directOk) return YES;
        NSData *errData = [[errPipe fileHandleForReading] readDataToEndOfFile];
        NSString *errMsg = [[NSString alloc] initWithData:errData encoding:NSUTF8StringEncoding];
        errMsg = [errMsg stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (errorOut) {
            *errorOut = errMsg.length > 0
                ? errMsg
                : [NSString stringWithFormat:@"piano-charge-config 退出码 %d", task.terminationStatus];
        }
        return NO;
    }
    return YES;
}

+ (BOOL)writeThermalProfile:(NSString *)profile {
    if (![profile isEqualToString:@"cool"] &&
        ![profile isEqualToString:@"balanced"] &&
        ![profile isEqualToString:@"performance"]) {
        return NO;
    }
    NSString *dir = [kProfilePath stringByDeletingLastPathComponent];
    if (access(dir.fileSystemRepresentation, W_OK) != 0 &&
        access(kProfilePath.fileSystemRepresentation, W_OK) != 0) {
        return NO;
    }
    NSString *content = [profile stringByAppendingString:@"\n"];
    return [content writeToFile:kProfilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

- (void)resolveWifiInterfaceName {
    if (_wifiBsdName[0] != '\0') return;
    static const char *const kWifiServices[2] = { "PianoWifi", "IO80211Interface" };
    for (size_t i = 0; i < 2 && _wifiBsdName[0] == '\0'; ++i) {
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kWifiServices[i]));
        if (!svc) continue;
        CFTypeRef nameRef = IORegistryEntrySearchCFProperty(svc, kIOServicePlane, CFSTR("BSD Name"),
                                                            kCFAllocatorDefault, kIORegistryIterateRecursively);
        IOObjectRelease(svc);
        if (nameRef) {
            if (CFGetTypeID(nameRef) == CFStringGetTypeID()) {
                CFStringGetCString((CFStringRef)nameRef, _wifiBsdName, sizeof(_wifiBsdName), kCFStringEncodingUTF8);
            }
            CFRelease(nameRef);
        }
    }
}

- (PianoNetLinkKind)classifyInterfaceName:(const char *)name {
    if (!name || name[0] == '\0') return PianoNetLinkNone;
    if (_wifiBsdName[0] != '\0') {
        if (strcmp(name, _wifiBsdName) == 0) return PianoNetLinkWiFi;
    } else if (strcmp(name, "en0") == 0 || strcmp(name, "en1") == 0) {
        return PianoNetLinkWiFi;
    }
    if (strncmp(name, "pdp_ip", 6) == 0) return PianoNetLinkCellular;
    return PianoNetLinkEthernet;
}

- (PianoCpuSample)sampleCpu {
    PianoCpuSample out = {0};
    natural_t cpuCount = 0;
    processor_info_array_t cpuInfo = NULL;
    mach_msg_type_number_t numCpuInfo = 0;
    kern_return_t kr = host_processor_info(_host, PROCESSOR_CPU_LOAD_INFO, &cpuCount, &cpuInfo, &numCpuInfo);
    if (kr != KERN_SUCCESS || !cpuInfo || cpuCount == 0) return out;

    uint64_t user = 0, nice = 0, sys = 0, idle = 0;
    for (natural_t i = 0; i < cpuCount; ++i) {
        const integer_t *ticks = &cpuInfo[(size_t)i * CPU_STATE_MAX];
        user += (uint32_t)ticks[CPU_STATE_USER];
        nice += (uint32_t)ticks[CPU_STATE_NICE];
        sys  += (uint32_t)ticks[CPU_STATE_SYSTEM];
        idle += (uint32_t)ticks[CPU_STATE_IDLE];
    }
    vm_deallocate(mach_task_self(), (vm_address_t)cpuInfo, (vm_size_t)numCpuInfo * sizeof(integer_t));

    if (_havePrevCpu) {
        uint64_t dUser = (user - _prevUser) + (nice - _prevNice);
        uint64_t dSys  = sys - _prevSys;
        uint64_t dIdle = idle - _prevIdle;
        uint64_t dTot  = dUser + dSys + dIdle;
        if (dTot == 0) return _lastCpuSample;
        out.userPercent   = 100.0 * (double)dUser / (double)dTot;
        out.systemPercent = 100.0 * (double)dSys / (double)dTot;
        out.totalPercent  = 100.0 * (double)(dUser + dSys) / (double)dTot;
        out.valid = YES;
        _lastCpuSample = out;
    }
    _prevUser = user;
    _prevNice = nice;
    _prevSys  = sys;
    _prevIdle = idle;
    _havePrevCpu = YES;
    return out;
}

- (PianoMemSample)sampleMemory {
    PianoMemSample out = {0};
    out.totalBytes = _totalMemBytes;
    vm_statistics64_data_t vm = {0};
    /* XNU 27.0.1 expects <= 62 integer_t words (SDK macro can be 104); REV1 (38) covers all fields we read. */
    mach_msg_type_number_t count = (HOST_VM_INFO64_COUNT > 38 ? 38 : HOST_VM_INFO64_COUNT);
    kern_return_t kr = host_statistics64(_host, HOST_VM_INFO64, (host_info64_t)&vm, &count);
    if (kr != KERN_SUCCESS) return out;

    uint64_t appPages = vm.internal_page_count > vm.purgeable_count
        ? (vm.internal_page_count - vm.purgeable_count) : 0;
    uint64_t wiredPages = vm.wire_count;
    uint64_t compPages = vm.compressor_page_count;

    out.appBytes = appPages * (uint64_t)_pageSize;
    out.wiredBytes = wiredPages * (uint64_t)_pageSize;
    out.compressedBytes = compPages * (uint64_t)_pageSize;
    out.usedBytes = (appPages + wiredPages + compPages) * (uint64_t)_pageSize;
    out.availableBytes = out.totalBytes > out.usedBytes ? (out.totalBytes - out.usedBytes) : 0;
    if (out.totalBytes > 0) {
        out.usedPercent = piano_clamp_percent(100.0 * (double)out.usedBytes / (double)out.totalBytes);
    }
    out.valid = YES;
    return out;
}

- (PianoNetSample)sampleNetwork {
    uint64_t nowNs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (_haveNetSample && nowNs >= _prevNetNs && (nowNs - _prevNetNs) < 50000000ULL) {
        return _lastNetSample;
    }

    PianoNetSample out = {0};
    [self resolveWifiInterfaceName];

    int mib[6] = { CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0 };
    size_t len = 0;
    BOOL sysctlOk = NO;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        size_t needed = 0;
        if (sysctl(mib, 6, NULL, &needed, NULL, 0) != 0 || needed == 0) {
            return _haveNetSample ? _lastNetSample : out;
        }
        size_t targetCap = needed + (needed >> 2) + 2048;
        if (attempt > 0 && _netBufCap * 2 > targetCap) targetCap = _netBufCap * 2;
        if (targetCap > _netBufCap) {
            uint8_t *nb = (uint8_t *)realloc(_netBuf, targetCap);
            if (!nb) return _haveNetSample ? _lastNetSample : out;
            _netBuf = nb;
            _netBufCap = targetCap;
        }
        len = _netBufCap;
        if (sysctl(mib, 6, _netBuf, &len, NULL, 0) == 0 && len > 0) {
            sysctlOk = YES;
            break;
        }
        if (errno != ENOMEM) return _haveNetSample ? _lastNetSample : out;
    }
    if (!sysctlOk) return _haveNetSample ? _lastNetSample : out;

    PianoIfCounter curIfs[kPianoMaxTrackedIfs];
    unsigned curIfCount = 0;
    uint64_t tickDeltaRx = 0, tickDeltaTx = 0;
    uint64_t totalRxPkts = 0, totalTxPkts = 0, totalErrs = 0;

    int bestRank = 0;
    uint64_t bestTraffic = 0;
    PianoNetLinkKind bestKind = PianoNetLinkNone;
    char bestName[16] = {0};

    size_t off = 0;
    const size_t minDlOffset = sizeof(struct if_msghdr2) + offsetof(struct sockaddr_dl, sdl_data);
    PianoRtMsgView view;
    while (piano_rtmsg_next(_netBuf, len, &off, &view)) {
        if (view.type == RTM_IFINFO2 && view.msglen >= minDlOffset) {
            struct if_msghdr2 ifm2;
            memcpy(&ifm2, view.payload, sizeof(ifm2));
            const int reqFlags = IFF_UP | IFF_RUNNING;
            if ((ifm2.ifm_flags & reqFlags) == reqFlags && !(ifm2.ifm_flags & IFF_LOOPBACK)) {
                char ifname[16];
                if (piano_extract_rt_ifname(view.payload, view.msglen,
                                            sizeof(struct if_msghdr2),
                                            offsetof(struct sockaddr_dl, sdl_family),
                                            offsetof(struct sockaddr_dl, sdl_nlen),
                                            offsetof(struct sockaddr_dl, sdl_data),
                                            AF_LINK, ifname, sizeof(ifname)) &&
                    piano_is_counted_net_interface(ifname)) {
                    uint64_t ib = ifm2.ifm_data.ifi_ibytes;
                    uint64_t ob = ifm2.ifm_data.ifi_obytes;
                    totalRxPkts += ifm2.ifm_data.ifi_ipackets;
                    totalTxPkts += ifm2.ifm_data.ifi_opackets;
                    totalErrs += ifm2.ifm_data.ifi_ierrors + ifm2.ifm_data.ifi_oerrors;
                    uint64_t ifDelta = 0;

                    if (_haveNetSample) {
                        for (unsigned p = 0; p < _prevIfCount; ++p) {
                            if (_prevIfs[p].index == ifm2.ifm_index &&
                                strcmp(_prevIfs[p].name, ifname) == 0) {
                                uint64_t dRx = ib >= _prevIfs[p].ibytes ? (ib - _prevIfs[p].ibytes) : 0;
                                uint64_t dTx = ob >= _prevIfs[p].obytes ? (ob - _prevIfs[p].obytes) : 0;
                                tickDeltaRx += dRx;
                                tickDeltaTx += dTx;
                                ifDelta = dRx + dTx;
                                break;
                            }
                        }
                    }

                    if (curIfCount < kPianoMaxTrackedIfs) {
                        PianoIfCounter *slot = &curIfs[curIfCount++];
                        slot->index = ifm2.ifm_index;
                        memcpy(slot->name, ifname, sizeof(slot->name));
                        slot->ibytes = ib;
                        slot->obytes = ob;
                    }

                    PianoNetLinkKind kind = [self classifyInterfaceName:ifname];
                    int rank = (ifDelta > 0) ? 4 : ((ib > 0) ? (kind == PianoNetLinkWiFi ? 3 : 2) : 1);
                    if (rank > bestRank || (rank == bestRank && ifDelta > bestTraffic)) {
                        bestRank = rank;
                        bestTraffic = ifDelta;
                        bestKind = kind;
                        memcpy(bestName, ifname, sizeof(bestName));
                    }
                }
            }
        }
    }

    uint64_t prevCumRx = _cumulativeRx;
    uint64_t prevCumTx = _cumulativeTx;
    _cumulativeRx += tickDeltaRx;
    _cumulativeTx += tickDeltaTx;

    double dtSec = (_haveNetSample && nowNs > _prevNetNs) ? (double)(nowNs - _prevNetNs) / 1e9 : 0.0;
    out.valid = YES;
    out.activeLink = curIfCount > 0;
    out.primaryKind = out.activeLink ? bestKind : PianoNetLinkNone;
    memcpy(out.primaryInterface, bestName, sizeof(out.primaryInterface));
    if (_haveNetSample && dtSec <= 15.0) {
        out.rxBytesPerSec = piano_compute_net_rate(prevCumRx, _cumulativeRx, dtSec);
        out.txBytesPerSec = piano_compute_net_rate(prevCumTx, _cumulativeTx, dtSec);
    }
    out.sessionRxBytes = _cumulativeRx;
    out.sessionTxBytes = _cumulativeTx;
    out.totalRxPackets = totalRxPkts;
    out.totalTxPackets = totalTxPkts;
    out.totalErrors = totalErrs;

    _prevIfCount = curIfCount;
    if (curIfCount > 0) memcpy(_prevIfs, curIfs, (size_t)curIfCount * sizeof(PianoIfCounter));
    _prevNetNs = nowNs;
    _haveNetSample = YES;
    _lastNetSample = out;
    return out;
}

- (PianoThermalSample)sampleThermal {
    PianoThermalSample t;
    memset(&t, 0, sizeof(t));
    strlcpy(t.thermalState, "normal", sizeof(t.thermalState));
    strlcpy(t.activeProfile, "balanced", sizeof(t.activeProfile));
    t.gpuMaxAvailMhz = 1100;

    if (!_thermal) {
        _thermal = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoThermal"));
    }
    NSDictionary *pt = copyServiceProps(_thermal);
    if (pt) {
        t.valid = YES;
        NSDictionary *temps = pt[@"TemperaturesDeciC"];
        if ([temps isKindOfClass:[NSDictionary class]]) {
            t.cpu0C = [temps[@"cpu0"] doubleValue] / 10.0;
            t.cpu1C = [temps[@"cpu1"] doubleValue] / 10.0;
            t.gpuC  = [temps[@"gpu"] doubleValue] / 10.0;
        }
        NSDictionary *board = pt[@"BoardTemperaturesDeciC"];
        if ([board isKindOfClass:[NSDictionary class]]) {
            t.battC = [board[@"batt"] doubleValue] / 10.0;
            t.xoC   = [board[@"xo"] doubleValue] / 10.0;
        }
        NSDictionary *freq = pt[@"CpuFreq"];
        if ([freq isKindOfClass:[NSDictionary class]]) {
            t.cpu0Mhz = [freq[@"cluster0-MHz"] intValue];
            t.cpu1Mhz = [freq[@"cluster1-MHz"] intValue];
        }
        NSString *st = pt[@"ThermalState"];
        if ([st isKindOfClass:[NSString class]] && st.length > 0) {
            strlcpy(t.thermalState, st.UTF8String, sizeof(t.thermalState));
        }
        if (pt[@"piano-thermal-profile"]) {
            t.profileNum = [pt[@"piano-thermal-profile"] intValue];
        }
    }

    char buf[4096];
    if (readSysctlStr("machdep.piano_cpufreq_state", buf, sizeof(buf))) {
        t.valid = YES;
        int skinMc = 0, skinValid = 0;
        if (parseIntAfter(buf, "skin_mC=", &skinMc)) t.skinC = skinMc / 1000.0;
        if (parseIntAfter(buf, "skin_valid=", &skinValid)) t.skinValid = (skinValid != 0);
        const char *c0 = strstr(buf, "| c0 ");
        if (c0) {
            parseIntAfter(c0, "now_mhz=", &t.cpu0Mhz);
            parseIntAfter(c0, "ceil_mhz=", &t.cpu0Ceil);
            parseIntAfter(c0, "limit_mhz=", &t.cpu0Limit);
            int hot0 = 0;
            if (t.cpu0C <= 0.1 && parseIntAfter(c0, "hot_dC=", &hot0)) t.cpu0C = hot0 / 10.0;
        }
        const char *c1 = strstr(buf, "| c1 ");
        if (c1) {
            parseIntAfter(c1, "now_mhz=", &t.cpu1Mhz);
            parseIntAfter(c1, "ceil_mhz=", &t.cpu1Ceil);
            parseIntAfter(c1, "limit_mhz=", &t.cpu1Limit);
            int hot1 = 0;
            if (t.cpu1C <= 0.1 && parseIntAfter(c1, "hot_dC=", &hot1)) t.cpu1C = hot1 / 10.0;
        }
        const char *su = strstr(buf, "| su ");
        if (su) {
            int fc = 0, sch = 0;
            if (parseIntAfter(su, "fc=", &fc)) t.fastChannelActive = (fc != 0);
            if (parseIntAfter(su, "schedutil=", &sch)) t.schedutilActive = (sch != 0);
        }
    }

    int gpuAvail = 0, gpuUser = 0, gpuIrq = 0, gpuFloor = 0, gpuDeadline = 0;
    if (readSysctlInt("machdep.piano_gpu_max_available_mhz", &gpuAvail) && gpuAvail > 0) {
        t.gpuMaxAvailMhz = gpuAvail;
    }
    if (readSysctlInt("machdep.piano_gpu_max_mhz", &gpuUser) && gpuUser > 0) {
        t.gpuCapMhz = gpuUser;
    } else {
        t.gpuCapMhz = t.gpuMaxAvailMhz;
    }
    if (readSysctlInt("machdep.piano_gpu_irq_active", &gpuIrq)) t.gpuIrqActive = (gpuIrq != 0);
    if (readSysctlInt("machdep.piano_gpu_input_floor", &gpuFloor)) t.gpuInputFloorMhz = gpuFloor;
    if (readSysctlInt("machdep.piano_gpu_deadline_boost", &gpuDeadline)) t.gpuDeadlineBoost = (gpuDeadline != 0);

    double peak = t.cpu0C;
    if (t.cpu1C > peak) peak = t.cpu1C;
    if (t.gpuC > peak) peak = t.gpuC;
    t.socPeakC = peak;

    NSString *s = [NSString stringWithContentsOfFile:kProfilePath encoding:NSUTF8StringEncoding error:nil];
    s = [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if ([s isEqualToString:@"cool"] || [s isEqualToString:@"balanced"] || [s isEqualToString:@"performance"]) {
        strlcpy(t.activeProfile, s.UTF8String, sizeof(t.activeProfile));
    } else if (t.profileNum == 1) {
        strlcpy(t.activeProfile, "cool", sizeof(t.activeProfile));
    } else if (t.profileNum == 3) {
        strlcpy(t.activeProfile, "performance", sizeof(t.activeProfile));
    } else {
        int lpm = 0, hpm = 0;
        if (readSysctlInt("machdep.piano_policy_lpm", &lpm) && lpm != 0) {
            strlcpy(t.activeProfile, "cool", sizeof(t.activeProfile));
        } else if (readSysctlInt("machdep.piano_policy_hpm", &hpm) && hpm != 0) {
            strlcpy(t.activeProfile, "performance", sizeof(t.activeProfile));
        }
    }

    return t;
}

- (void)sampleIPv4AddressesInto:(PianoMenuDetails *)out primaryInterface:(const char *)primaryIf {
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0 || !ifap) return;

    size_t listUsed = 0;
    BOOL primaryRoutable = NO;
    for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_name || !ifa->ifa_addr) continue;
        if (ifa->ifa_addr->sa_family != AF_INET) continue;
        if ((ifa->ifa_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) continue;
        if (ifa->ifa_flags & IFF_LOOPBACK) continue;
        if (!piano_is_counted_net_interface(ifa->ifa_name)) continue;

        char ipBuf[INET_ADDRSTRLEN] = {0};
        const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
        if (!inet_ntop(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf))) continue;
        BOOL routable = (strncmp(ipBuf, "169.254.", 8) != 0);

        BOOL isPrimaryIf = (primaryIf && primaryIf[0] != '\0' && strcmp(ifa->ifa_name, primaryIf) == 0);
        if (isPrimaryIf) {
            if (out->primaryIpv4[0] == '\0' || (!primaryRoutable && routable)) {
                snprintf(out->primaryIpv4, sizeof(out->primaryIpv4), "%s", ipBuf);
                primaryRoutable = routable;
            }
        }

        if (listUsed < sizeof(out->activeIfList) - 4) {
            int wrote = snprintf(out->activeIfList + listUsed,
                                 sizeof(out->activeIfList) - listUsed,
                                 "%s%s:%s", listUsed ? " · " : "", ifa->ifa_name, ipBuf);
            if (wrote > 0) {
                size_t adv = (size_t)wrote;
                listUsed += (adv < sizeof(out->activeIfList) - listUsed) ? adv : (sizeof(out->activeIfList) - 1 - listUsed);
            }
        }
    }
    freeifaddrs(ifap);
}

- (PianoMenuDetails)sampleMenuDetailsForPrimaryInterface:(const char *)primaryIf
                                                 thermal:(PianoThermalSample)thermal {
    PianoMenuDetails out = {0};

    // Populate Prime (c1, 2P) first, then Perf (c0, 6E) — matches OnePlus Bento ordering!
    if (thermal.cpu1Mhz > 0 || thermal.cpu1Ceil > 0) {
        PianoClusterInfo *c = &out.clusters[out.clusterCount++];
        c->cores = 2;
        c->currentKhz = (uint32_t)thermal.cpu1Mhz * 1000u;
        c->maxKhz = 4320000u;
        c->ceilingKhz = (uint32_t)(thermal.cpu1Ceil > 0 ? thermal.cpu1Ceil : 4320) * 1000u;
        if (thermal.cpu1C > 0.1) {
            c->tempValid = YES;
            c->tempC = thermal.cpu1C;
        }
        c->valid = thermal.cpu1Mhz > 0;
    }
    if (thermal.cpu0Mhz > 0 || thermal.cpu0Ceil > 0) {
        PianoClusterInfo *c = &out.clusters[out.clusterCount++];
        c->cores = 6;
        c->currentKhz = (uint32_t)thermal.cpu0Mhz * 1000u;
        c->maxKhz = 3532000u;
        c->ceilingKhz = (uint32_t)(thermal.cpu0Ceil > 0 ? thermal.cpu0Ceil : 3532) * 1000u;
        if (thermal.cpu0C > 0.1) {
            c->tempValid = YES;
            c->tempC = thermal.cpu0C;
        }
        c->valid = thermal.cpu0Mhz > 0;
    }

    if (thermal.socPeakC > 0.1) {
        out.cpuTempValid = YES;
        out.cpuTempC = thermal.socPeakC;
    }
    if (thermal.cpu1Ceil > 0 && thermal.cpu1Limit > 0) {
        uint32_t pct = (uint32_t)llround(100.0 * (double)thermal.cpu1Limit / (double)thermal.cpu1Ceil);
        if (pct > 100) pct = 100;
        out.speedLimitValid = YES;
        out.cpuSpeedLimitPct = pct;
    } else {
        out.speedLimitValid = YES;
        out.cpuSpeedLimitPct = 100;
    }

    double loads[3] = {0};
    if (getloadavg(loads, 3) >= 3) {
        out.loadValid = YES;
        out.load1m = loads[0];
        out.load5m = loads[1];
        out.load15m = loads[2];
    }

    struct xsw_usage xsw = {0};
    size_t xswSize = sizeof(xsw);
    if (sysctlbyname("vm.swapusage", &xsw, &xswSize, NULL, 0) == 0 && xswSize >= sizeof(xsw)) {
        out.swapValid = YES;
        out.swapUsedBytes = xsw.xsu_used;
        out.swapTotalBytes = xsw.xsu_total;
    }

    int pressure = 0;
    if (readSysctlInt("kern.memorystatus_vm_pressure_level", &pressure)) {
        out.pressureValid = YES;
        out.pressureLevel = pressure;
    }

    [self sampleIPv4AddressesInto:&out primaryInterface:primaryIf];

    if (thermal.gpuMaxAvailMhz > 0) {
        out.gpuValid = YES;
        out.gpuMaxMhz = (uint32_t)thermal.gpuMaxAvailMhz;
        out.gpuCeilingMhz = (uint32_t)(thermal.gpuCapMhz > 0 ? thermal.gpuCapMhz : thermal.gpuMaxAvailMhz);
        out.gpuIrqActive = thermal.gpuIrqActive;
    }

    CGDisplayModeRef dmode = CGDisplayCopyDisplayMode(CGMainDisplayID());
    if (dmode) {
        size_t pw = CGDisplayModeGetPixelWidth(dmode);
        size_t ph = CGDisplayModeGetPixelHeight(dmode);
        double hz = CGDisplayModeGetRefreshRate(dmode);
        if (pw > 0 && ph > 0) {
            out.displayValid = YES;
            out.displayWidthPx = (uint32_t)pw;
            out.displayHeightPx = (uint32_t)ph;
            out.displayRefreshHz = hz > 1.0 ? (uint32_t)llround(hz) : 0;
        }
        CGDisplayModeRelease(dmode);
    }
    if (!_dpu) {
        _dpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoDpu"));
    }
    if (_dpu) {
        int64_t dpuHz = 0;
        if (regReadInt64(_dpu, CFSTR("piano-dpu-refresh-hz"), &dpuHz) && dpuHz > 0) {
            out.displayValid = YES;
            out.displayRefreshHz = (uint32_t)dpuHz;
        }
    }

    if (!_backlight) {
        _backlight = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleARMBacklight"));
    }
    if (_backlight) {
        CFTypeRef dpRef = IORegistryEntryCreateCFProperty(_backlight, CFSTR("IODisplayParameters"),
                                                          kCFAllocatorDefault, 0);
        if (dpRef && CFGetTypeID(dpRef) == CFDictionaryGetTypeID()) {
            CFTypeRef bRef = CFDictionaryGetValue((CFDictionaryRef)dpRef, CFSTR("brightness"));
            if (bRef && CFGetTypeID(bRef) == CFDictionaryGetTypeID()) {
                CFDictionaryRef bDict = (CFDictionaryRef)bRef;
                int64_t val = 0, bmin = 0, bmax = 0;
                (void)cfReadInt64(bDict, CFSTR("min"), &bmin);
                if (cfReadInt64(bDict, CFSTR("value"), &val) &&
                    cfReadInt64(bDict, CFSTR("max"), &bmax) && bmax > bmin) {
                    int pct = (int)llround(100.0 * (double)(val - bmin) / (double)(bmax - bmin));
                    if (pct < 0) pct = 0;
                    if (pct > 100) pct = 100;
                    out.backlightValid = YES;
                    out.backlightPct = pct;
                }
            }
        }
        if (dpRef) CFRelease(dpRef);
    }

    struct statfs fs;
    if (statfs("/System/Volumes/Data", &fs) == 0 || statfs("/", &fs) == 0) {
        uint64_t bsize = (uint64_t)fs.f_bsize;
        uint64_t total = (uint64_t)fs.f_blocks * bsize;
        uint64_t avail = (uint64_t)fs.f_bavail * bsize;
        if (total > 0) {
            out.storageValid = YES;
            out.storageTotalBytes = total;
            out.storageAvailBytes = avail;
            out.storageUsedBytes = total > avail ? (total - avail) : 0;
        }
    }

    struct timeval bt = {0};
    size_t btSize = sizeof(bt);
    if (sysctlbyname("kern.boottime", &bt, &btSize, NULL, 0) == 0 && bt.tv_sec > 0) {
        time_t nowSec = time(NULL);
        if (nowSec > bt.tv_sec) {
            out.uptimeValid = YES;
            out.uptimeSeconds = (uint64_t)(nowSec - bt.tv_sec);
        }
    }
    (void)readSysctlStr("kern.osrelease", out.kernelRelease, sizeof(out.kernelRelease));

    return out;
}

- (PianoPowerSample)readPowerFull:(BOOL)full {
    PianoPowerSample out = {0};
    out.timeToFullMin = 65535;
    out.timeToEmptyMin = 65535;

    if (!_battery) {
        _battery = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    }
    io_service_t batt = _battery;
    if (!batt) return out;

    BOOL rawExt = NO, ext = NO;
    BOOL hasRawExt = regReadBool(batt, CFSTR("AppleRawExternalConnected"), &rawExt);
    BOOL hasExt = regReadBool(batt, CFSTR(kIOPMPSExternalConnectedKey), &ext);
    out.externalConnected = hasExt ? ext : rawExt;
    out.online = hasRawExt ? rawExt : ext;
    (void)regReadBool(batt, CFSTR(kIOPMPSIsChargingKey), &out.charging);
    (void)regReadBool(batt, CFSTR("FullyCharged"), &out.fullyCharged);

    int64_t volt = 0, amp = 0;
    if (regReadInt64(batt, CFSTR(kIOPMPSVoltageKey), &volt) && volt > 0) {
        out.voltageMv = (int)volt;
    }
    if (regReadInt64(batt, CFSTR("InstantAmperage"), &amp) ||
        regReadInt64(batt, CFSTR(kIOPMPSAmperageKey), &amp)) {
        out.amperageMa = (int)signExtend32IfNeeded(amp);
    }

    CFTypeRef telRef = IORegistryEntryCreateCFProperty(batt, CFSTR("PowerTelemetryData"), kCFAllocatorDefault, 0);
    if (telRef && CFGetTypeID(telRef) == CFDictionaryGetTypeID()) {
        CFDictionaryRef tel = (CFDictionaryRef)telRef;
        int64_t vin = 0, iin = 0, pin = 0, pbatt = 0, load = 0;
        BOOL hasPin = cfReadInt64(tel, CFSTR("SystemPowerIn"), &pin);
        BOOL hasBatt = cfReadInt64(tel, CFSTR("BatteryPower"), &pbatt);
        BOOL hasLoad = cfReadInt64(tel, CFSTR("SystemLoad"), &load);
        if (cfReadInt64(tel, CFSTR("SystemVoltageIn"), &vin) && vin > 0) out.systemVoltageInMv = (uint32_t)vin;
        if (cfReadInt64(tel, CFSTR("SystemCurrentIn"), &iin) && iin > 0) out.systemCurrentInMa = (uint32_t)iin;
        if (hasPin && pin > 0) out.systemPowerInMw = (uint64_t)pin;
        if (hasBatt) out.batteryPowerMw = pbatt;
        if (hasLoad && load > 0) out.systemLoadMw = (uint64_t)load;
        out.telemetryValid = hasPin || hasBatt || hasLoad;
    }
    if (telRef) CFRelease(telRef);

    // Fallback telemetry from Voltage * InstantAmperage + AdapterDetails for Xiaomi Pad 8 Pro
    if (!out.telemetryValid && out.voltageMv > 0) {
        out.batteryPowerMw = ((int64_t)out.voltageMv * (int64_t)out.amperageMa) / 1000LL;
        if (out.batteryPowerMw < 0) {
            out.systemLoadMw = (uint64_t)(-out.batteryPowerMw);
        } else if (out.online) {
            out.systemPowerInMw = (uint64_t)out.batteryPowerMw;
        }
    }

    CFTypeRef adRef = IORegistryEntryCreateCFProperty(batt, CFSTR(kIOPMPSAdapterDetailsKey), kCFAllocatorDefault, 0);
    if (adRef && CFGetTypeID(adRef) == CFDictionaryGetTypeID()) {
        CFDictionaryRef ad = (CFDictionaryRef)adRef;
        int64_t watts = 0, av = 0, ac = 0;
        if (cfReadInt64(ad, CFSTR(kIOPMPSAdapterDetailsWattsKey), &watts) && watts > 0) {
            out.adapterWatts = (uint32_t)watts;
        }
        if (out.systemVoltageInMv == 0 && cfReadInt64(ad, CFSTR("AdapterVoltage"), &av) && av > 0) {
            out.systemVoltageInMv = (uint32_t)av;
        }
        if (out.systemCurrentInMa == 0 && cfReadInt64(ad, CFSTR("Current"), &ac) && ac > 0) {
            out.systemCurrentInMa = (uint32_t)ac;
        }
        CFTypeRef descRef = CFDictionaryGetValue(ad, CFSTR(kIOPMPSAdapterDetailsDescriptionKey));
        if (descRef && CFGetTypeID(descRef) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)descRef, out.adapterDescription,
                               sizeof(out.adapterDescription), kCFStringEncodingUTF8);
        }
    }
    if (adRef) CFRelease(adRef);

    out.valid = hasRawExt || hasExt || out.telemetryValid || out.voltageMv > 0;

    // Always read battery percentage so the menu-bar capsule pill stays accurate while idle.
    {
        int64_t curCap = 0, maxCap = 100;
        if (regReadInt64(batt, CFSTR(kIOPMPSCurrentCapacityKey), &curCap)) {
            if (regReadInt64(batt, CFSTR(kIOPMPSMaxCapacityKey), &maxCap) && maxCap > 0 && maxCap != 100) {
                out.percent = (int)((curCap * 100 + maxCap / 2) / maxCap);
            } else {
                out.percent = (int)curCap;
            }
            if (out.percent < 0) out.percent = 0;
            if (out.percent > 100) out.percent = 100;
            out.valid = YES;
        }
    }

    if (full) {
        int64_t temp = 0, ttf = 65535, tte = 65535;
        if (regReadInt64(batt, CFSTR("Temperature"), &temp)) {
            out.temperatureC = (double)signExtend32IfNeeded(temp) / 100.0;
            if (out.temperatureC > -40.0 && out.temperatureC < 120.0) {
                out.temperatureValid = YES;
            }
        }
        if (regReadInt64(batt, CFSTR("AvgTimeToFull"), &ttf) && ttf > 0 && ttf < 65535) {
            out.timeToFullMin = (unsigned)ttf;
        }
        if (regReadInt64(batt, CFSTR("AvgTimeToEmpty"), &tte) && tte > 0 && tte < 65535) {
            out.timeToEmptyMin = (unsigned)tte;
        }
    }

    // Read PianoPower (ChargeMeter / MiPPS / SC8541 / Health / Dual-pack)
    if (!_pianoPower) {
        _pianoPower = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPower"));
    }
    if (_pianoPower) {
        out.pianoPowerPresent = YES;
        CFTypeRef mippsRef = IORegistryEntryCreateCFProperty(_pianoPower, CFSTR("PianoMipps"), kCFAllocatorDefault, 0);
        if (mippsRef && CFGetTypeID(mippsRef) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)mippsRef, out.mippsText, sizeof(out.mippsText), kCFStringEncodingUTF8);
            if (strstr(out.mippsText, "MiPPS ready") != NULL) out.mippsKeyReady = YES;
        }
        if (mippsRef) CFRelease(mippsRef);

        CFTypeRef pdoRef = IORegistryEntryCreateCFProperty(_pianoPower, CFSTR("McaScanPdos"), kCFAllocatorDefault, 0);
        if (pdoRef && CFGetTypeID(pdoRef) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)pdoRef, out.pdosText, sizeof(out.pdosText), kCFStringEncodingUTF8);
        }
        if (pdoRef) CFRelease(pdoRef);

        CFTypeRef chgRef = IORegistryEntryCreateCFProperty(_pianoPower, CFSTR("PianoCharge"), kCFAllocatorDefault, 0);
        if (chgRef && CFGetTypeID(chgRef) == CFDictionaryGetTypeID()) {
            CFDictionaryRef chg = (CFDictionaryRef)chgRef;
            int64_t val = 0;
            if (cfReadInt64(chg, CFSTR("VBUS"), &val) && val >= 0) out.vbusMv = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("IBUS"), &val) && val >= 0) out.ibusMa = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("InputMW"), &val) && val >= 0 && val < 250000) out.inputMw = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("BatteryMW"), &val)) out.batteryMw = (int32_t)signExtend32IfNeeded(val);
            if (cfReadInt64(chg, CFSTR("ContractMV"), &val) && val >= 0) out.contractMv = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("ContractMA"), &val) && val >= 0) out.contractMa = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("AppliedICL"), &val) && val >= 0) out.appliedIclMa = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("AICL"), &val) && val >= 0) out.aiclMa = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("AppliedFCC"), &val) && val >= 0) out.appliedFccMa = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("FV"), &val) && val >= 0) out.floatVoltageMv = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("CPPresent"), &val)) out.cpPresent = (val != 0);
            if (cfReadInt64(chg, CFSTR("CPArmed"), &val)) out.cpArmed = (val != 0);
            if (cfReadInt64(chg, CFSTR("CPSwitching"), &val)) out.cpSwitching = (val != 0);
            if (cfReadInt64(chg, CFSTR("CPFaults"), &val) && val >= 0) out.cpFaults = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("CPVbusMV"), &val) && val >= 0) out.cpVbusMv = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("CPIbusMA"), &val) && val >= 0) out.cpIbusMa = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("CPDieDeciC"), &val) && val > 0 && val < 2000) out.cpDieTempC = (double)val / 10.0;
            if (cfReadInt64(chg, CFSTR("Mode"), &val) && val >= 0) out.chargeMode = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("Protocol"), &val) && val >= 0) out.pdProtocol = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("EffectiveType"), &val) && val >= 0) out.effectiveType = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("PD"), &val)) out.pdActive = (val != 0);
            if (cfReadInt64(chg, CFSTR("HVPPS"), &val)) out.hvPps = (val != 0);
            if (cfReadInt64(chg, CFSTR("HVQC"), &val)) out.hvQc = (val != 0);

            // Live post-MiPPS PDO list from PianoCharge (overrides stale pre-MiPPS boot McaScanPdos)
            int64_t pdoCnt = 0;
            if (cfReadInt64(chg, CFSTR("McaPDOCount"), &pdoCnt) && pdoCnt > 0) {
                char livePdo[256] = "";
                size_t pos = 0;
                int limit = (int)(pdoCnt > 7 ? 7 : pdoCnt);
                for (int pi = 0; pi < limit; ++pi) {
                    NSString *kPdo = [NSString stringWithFormat:@"McaPDO%d", pi + 1];
                    NSString *kRaw = [NSString stringWithFormat:@"McaPDORawMA%d", pi + 1];
                    int64_t packed = 0, rawMa = 0;
                    if (!cfReadInt64(chg, (__bridge CFStringRef)kPdo, &packed) || packed <= 0) continue;
                    uint64_t u = (uint64_t)packed;
                    uint32_t minMv = (uint32_t)((u >> 32) & 0xffffu);
                    uint32_t maxMv = (uint32_t)((u >> 16) & 0xffffu);
                    uint32_t ma = (uint32_t)(u & 0xffffu);
                    if (cfReadInt64(chg, (__bridge CFStringRef)kRaw, &rawMa) && rawMa > (int64_t)ma) ma = (uint32_t)rawMa;
                    if (minMv == 0 || maxMv == 0 || ma == 0) continue;
                    int n = 0;
                    if (minMv == maxMv) {
                        n = snprintf(livePdo + pos, sizeof(livePdo) - pos, "%s%uV@%.1fA",
                                     pos ? " · " : "", maxMv / 1000u, (double)ma / 1000.0);
                    } else {
                        n = snprintf(livePdo + pos, sizeof(livePdo) - pos, "%s%u-%uV@%.1fA",
                                     pos ? " · " : "", minMv / 1000u, maxMv / 1000u, (double)ma / 1000.0);
                    }
                    if (n > 0 && pos + (size_t)n < sizeof(livePdo)) pos += (size_t)n;
                }
                if (pos > 0) {
                    snprintf(out.pdosText, sizeof(out.pdosText), "%s", livePdo);
                }
            }
            if (cfReadInt64(chg, CFSTR("HealthEnabled"), &val)) out.healthEnabled = (val != 0);
            if (cfReadInt64(chg, CFSTR("HealthHold"), &val)) out.healthHold = (val != 0);
            if (cfReadInt64(chg, CFSTR("HealthStop"), &val) && val >= 0) out.healthStopPct = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("HealthResume"), &val) && val >= 0) out.healthResumePct = (uint32_t)val;
            if (cfReadInt64(chg, CFSTR("HealthInhibitSeconds"), &val) && val >= 0) out.healthInhibitSec = (uint32_t)val;
            BOOL chargerAttached = (out.vbusMv >= 4000);
            if (!chargerAttached && cfReadInt64(chg, CFSTR("Connected"), &val) && val != 0 && out.vbusMv >= 3500) {
                chargerAttached = YES;
            }
            int64_t mippsAttachSeq = 0, mippsTriedSeq = 0;
            BOOL hasMippsSeq = cfReadInt64(chg, CFSTR("MiPPSAttachSeq"), &mippsAttachSeq) &&
                               cfReadInt64(chg, CFSTR("MiPPSTriedSeq"), &mippsTriedSeq);
            BOOL mippsCurrentAttach = chargerAttached &&
                (!hasMippsSeq || (mippsAttachSeq > 0 && mippsAttachSeq == mippsTriedSeq));
            if (cfReadInt64(chg, CFSTR("MiPPSVerified"), &val)) out.mippsVerified = mippsCurrentAttach && (val != 0);
            if (cfReadInt64(chg, CFSTR("MiPPSActive"), &val)) out.mippsActive = chargerAttached && (val != 0);
            if (!chargerAttached) {
                out.pdosText[0] = '\0';
                out.pdProtocol = 0;
                out.effectiveType = 0;
                out.pdActive = NO;
                out.hvPps = NO;
                out.hvQc = NO;
            }
            if (cfReadInt64(chg, CFSTR("MiPPSRuns"), &val) && val >= 0) out.mippsRuns = (uint32_t)val;
            if (mippsCurrentAttach) {
                if (cfReadInt64(chg, CFSTR("MiPPSLastCmd"), &val) && val >= 0) out.mippsLastCmd = (uint32_t)val;
                if (cfReadInt64(chg, CFSTR("MiPPSResultAdapter"), &val) && val >= 0) out.mippsAdapterId = (uint32_t)val;
                if (cfReadInt64(chg, CFSTR("MiPPSError"), &val)) out.mippsError = (int32_t)signExtend32IfNeeded(val);
            } else {
                out.mippsLastCmd = 0;
                out.mippsAdapterId = 0;
                out.mippsError = 0;
            }
            if (cfReadInt64(chg, CFSTR("Pack0Valid"), &val)) out.pack0Valid = (val != 0);
            if (cfReadInt64(chg, CFSTR("Pack1Valid"), &val)) out.pack1Valid = (val != 0);
            if (cfReadInt64(chg, CFSTR("Pack0SOC"), &val)) out.pack0Soc = (int)val;
            if (cfReadInt64(chg, CFSTR("Pack1SOC"), &val)) out.pack1Soc = (int)val;
            if (cfReadInt64(chg, CFSTR("Pack0MV"), &val)) out.pack0Mv = (int)val;
            if (cfReadInt64(chg, CFSTR("Pack1MV"), &val)) out.pack1Mv = (int)val;
            if (cfReadInt64(chg, CFSTR("Pack0MA"), &val)) out.pack0Ma = (int)signExtend32IfNeeded(val);
            if (cfReadInt64(chg, CFSTR("Pack1MA"), &val)) out.pack1Ma = (int)signExtend32IfNeeded(val);
            if (cfReadInt64(chg, CFSTR("Pack0TempDC"), &val)) out.pack0TempC = (double)signExtend32IfNeeded(val) / 10.0;
            if (cfReadInt64(chg, CFSTR("Pack1TempDC"), &val)) out.pack1TempC = (double)signExtend32IfNeeded(val) / 10.0;

            CFTypeRef pathRef = CFDictionaryGetValue(chg, CFSTR("ChargePathName"));
            if (pathRef && CFGetTypeID(pathRef) == CFStringGetTypeID()) {
                CFStringGetCString((CFStringRef)pathRef, out.chargePathName,
                                   sizeof(out.chargePathName), kCFStringEncodingUTF8);
            }

            // Use real PianoPower telemetry over the generic fallback!
            if (out.vbusMv >= 4000) {
                out.online = YES;
                out.systemVoltageInMv = out.vbusMv;
                out.systemCurrentInMa = out.ibusMa;
                out.systemPowerInMw = out.inputMw > 0 ? out.inputMw : (uint64_t)((uint64_t)out.vbusMv * out.ibusMa / 1000ULL);
                out.batteryPowerMw = out.batteryMw;
                double loadEst = (double)out.systemPowerInMw * 0.90 - (double)out.batteryMw;
                out.systemLoadMw = loadEst > 0 ? (uint64_t)loadEst : 0;
                out.telemetryValid = YES;
                out.valid = YES;
            } else {
                out.batteryPowerMw = out.batteryMw;
                out.systemLoadMw = out.batteryMw < 0 ? (uint64_t)(-out.batteryMw) : 0;
            }

            // Honest charger profile / fingerprint label
            double maxPdoW = (double)out.contractMv * (double)out.contractMa / 1000000.0;
            if (out.adapterWatts > maxPdoW) maxPdoW = (double)out.adapterWatts;
            if (!chargerAttached) {
                snprintf(out.adapterModelHint, sizeof(out.adapterModelHint), "未连接充电器");
            } else if (strstr(out.pdosText, "11000@6") || strstr(out.pdosText, "11000@5") || out.mippsVerified) {
                snprintf(out.adapterModelHint, sizeof(out.adapterModelHint), "%s",
                         out.mippsVerified ? "小米 MiPPS 67W+ 快充头" : "PPS 11V 高功率快充头");
            } else if (strstr(out.pdosText, "20000@5")) {
                snprintf(out.adapterModelHint, sizeof(out.adapterModelHint), "USB PD 100W 级充电器");
            } else if (strstr(out.pdosText, "20000@3")) {
                snprintf(out.adapterModelHint, sizeof(out.adapterModelHint), "USB PD 65W 级充电器");
            } else if (out.chargePathName[0] && strcmp(out.chargePathName, "none") != 0) {
                if (maxPdoW >= 1.0) {
                    snprintf(out.adapterModelHint, sizeof(out.adapterModelHint), "%s (≤%.0fW 推测)", out.chargePathName, maxPdoW);
                } else {
                    snprintf(out.adapterModelHint, sizeof(out.adapterModelHint), "%s", out.chargePathName);
                }
            } else {
                snprintf(out.adapterModelHint, sizeof(out.adapterModelHint), "未连接充电器");
            }
            if (out.adapterDescription[0] == '\0' && out.chargePathName[0] && strcmp(out.chargePathName, "none") != 0) {
                snprintf(out.adapterDescription, sizeof(out.adapterDescription), "%s", out.chargePathName);
            }
        }
        if (chgRef) CFRelease(chgRef);
    }

    return out;
}

@end
