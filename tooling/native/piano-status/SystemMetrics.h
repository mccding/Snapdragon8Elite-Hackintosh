// SPDX-License-Identifier: BSD-2-Clause-Patent
// System & thermal metrics reader for PianoStatus (Xiaomi Pad 8 Pro / SM8750).
#import <Foundation/Foundation.h>

typedef struct {
    BOOL valid;
    double totalPercent;
    double userPercent;
    double systemPercent;
} PianoCpuSample;

typedef struct {
    BOOL valid;
    uint64_t totalBytes;
    uint64_t usedBytes;
    uint64_t appBytes;
    uint64_t wiredBytes;
    uint64_t compressedBytes;
    uint64_t availableBytes;
    double usedPercent;
} PianoMemSample;

typedef NS_ENUM(NSInteger, PianoNetLinkKind) {
    PianoNetLinkNone = 0,
    PianoNetLinkWiFi,
    PianoNetLinkEthernet,
    PianoNetLinkCellular,
};

typedef struct {
    BOOL valid;
    BOOL activeLink;
    PianoNetLinkKind primaryKind;
    char primaryInterface[16];
    uint64_t rxBytesPerSec;
    uint64_t txBytesPerSec;
    uint64_t sessionRxBytes;
    uint64_t sessionTxBytes;
    uint64_t totalRxPackets;
    uint64_t totalTxPackets;
    uint64_t totalErrors;
} PianoNetSample;

typedef struct {
    unsigned cores;
    uint32_t currentKhz;
    uint32_t maxKhz;
    uint32_t ceilingKhz;
    double tempC;
    BOOL tempValid;
    BOOL valid;
} PianoClusterInfo;

enum { kPianoMaxClusters = 4 };

typedef struct {
    BOOL valid;
    double cpu0C;
    double cpu1C;
    double gpuC;
    double socPeakC;
    double skinC;
    double battC;
    double xoC;
    int cpu0Mhz;
    int cpu1Mhz;
    int cpu0Ceil;
    int cpu1Ceil;
    int cpu0Limit;
    int cpu1Limit;
    int gpuMaxAvailMhz;
    int gpuCapMhz;
    int gpuInputFloorMhz;
    int profileNum;
    BOOL gpuIrqActive;
    BOOL gpuDeadlineBoost;
    BOOL schedutilActive;
    BOOL fastChannelActive;
    BOOL skinValid;
    char thermalState[32];
    char activeProfile[16]; // "cool", "balanced", "performance"
} PianoThermalSample;

typedef struct {
    unsigned clusterCount;
    PianoClusterInfo clusters[kPianoMaxClusters];
    BOOL cpuTempValid;
    double cpuTempC;
    BOOL speedLimitValid;
    uint32_t cpuSpeedLimitPct;
    BOOL loadValid;
    double load1m;
    double load5m;
    double load15m;
    BOOL swapValid;
    uint64_t swapUsedBytes;
    uint64_t swapTotalBytes;
    BOOL pressureValid;
    int pressureLevel;

    char primaryIpv4[24];
    char activeIfList[64];

    BOOL gpuValid;
    uint32_t gpuMaxMhz;
    uint32_t gpuCeilingMhz;
    BOOL gpuIrqActive;

    BOOL displayValid;
    uint32_t displayWidthPx;
    uint32_t displayHeightPx;
    uint32_t displayRefreshHz;
    BOOL backlightValid;
    int backlightPct;

    BOOL storageValid;
    uint64_t storageTotalBytes;
    uint64_t storageUsedBytes;
    uint64_t storageAvailBytes;

    BOOL uptimeValid;
    uint64_t uptimeSeconds;
    char kernelRelease[32];
} PianoMenuDetails;

typedef struct {
    BOOL valid;
    BOOL online;
    BOOL externalConnected;
    BOOL charging;
    BOOL fullyCharged;
    int percent;
    int voltageMv;
    int amperageMa;
    double temperatureC;
    BOOL temperatureValid;
    unsigned timeToFullMin;
    unsigned timeToEmptyMin;
    uint32_t adapterWatts;
    char adapterDescription[64];
    BOOL telemetryValid;
    uint32_t systemVoltageInMv;
    uint32_t systemCurrentInMa;
    uint64_t systemPowerInMw;
    int64_t batteryPowerMw;
    uint64_t systemLoadMw;

    // PianoPower ChargeMeter / MiPPS / SC8541 / Bypass fields
    BOOL pianoPowerPresent;
    uint32_t vbusMv;
    uint32_t ibusMa;
    uint32_t inputMw;
    int32_t batteryMw;
    char chargePathName[32];
    uint32_t contractMv;
    uint32_t contractMa;
    uint32_t appliedIclMa;
    uint32_t aiclMa;
    uint32_t appliedFccMa;
    uint32_t floatVoltageMv;
    BOOL cpPresent;
    BOOL cpArmed;
    BOOL cpSwitching;
    uint32_t cpFaults;
    uint32_t cpVbusMv;
    uint32_t cpIbusMa;
    double cpDieTempC;
    uint32_t chargeMode;       // 0=5V, 1=9V Fixed, 2=PPS preferred
    uint32_t pdProtocol;       // 0=none, 1=PD Fixed, 2=PD PPS
    uint32_t effectiveType;    // MCA charger type: 5..8=QC, 10=PD, 11/12=PPS/MiPPS
    BOOL pdActive;
    BOOL hvPps;
    BOOL hvQc;
    BOOL healthEnabled;
    BOOL healthHold;
    uint32_t healthStopPct;
    uint32_t healthResumePct;
    uint32_t healthInhibitSec;
    BOOL mippsKeyReady;
    BOOL mippsVerified;
    BOOL mippsActive;
    uint32_t mippsRuns;
    uint32_t mippsLastCmd;
    uint32_t mippsAdapterId;
    int32_t mippsError;
    char mippsText[160];
    char pdosText[256];
    char adapterModelHint[96];
    BOOL isExactAdapterId;
    BOOL pack0Valid;
    BOOL pack1Valid;
    int pack0Soc;
    int pack1Soc;
    int pack0Mv;
    int pack1Mv;
    int pack0Ma;
    int pack1Ma;
    double pack0TempC;
    double pack1TempC;
} PianoPowerSample;

NS_ASSUME_NONNULL_BEGIN

@interface PianoMetricsCollector : NSObject

- (instancetype)init;
- (PianoCpuSample)sampleCpu;
- (PianoMemSample)sampleMemory;
- (PianoNetSample)sampleNetwork;
- (PianoThermalSample)sampleThermal;
- (PianoMenuDetails)sampleMenuDetailsForPrimaryInterface:(nullable const char *)primaryIf
                                                 thermal:(PianoThermalSample)thermal;
- (PianoPowerSample)readPowerFull:(BOOL)full;
+ (BOOL)writeThermalProfile:(NSString *)profile;
+ (BOOL)applyChargeConfigEnabled:(BOOL)enabled
                            stop:(uint32_t)stop
                          resume:(uint32_t)resume
                            mode:(uint32_t)mode
                  inhibitSeconds:(uint32_t)inhibitSec
                            save:(BOOL)save
                           error:(NSString *_Nullable *_Nullable)errorOut;

@end

NS_ASSUME_NONNULL_END
