// SPDX-License-Identifier: BSD-2-Clause-Patent
// User preference keys and value snapshot for PianoStatus menu bar and popover.
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

static NSString *const kPrefShowCpu            = @"ShowCPU";
static NSString *const kPrefShowMemory         = @"ShowMemory";
static NSString *const kPrefShowBarTemp        = @"ShowBarTemp";
static NSString *const kPrefBarTempMode        = @"BarTempMode"; // 0=SoC, 1=Skin, 2=Both
static NSString *const kPrefShowBarNetwork     = @"ShowBarNetwork";
static NSString *const kPrefShowPower          = @"ShowPower";
static NSString *const kPrefShowPowerOnBattery = @"ShowPowerOnBattery";
static NSString *const kPrefBarNetDualStacked  = @"BarNetDualStacked";

static NSString *const kPrefShowPanelCompute    = @"ShowPanelCompute";
static NSString *const kPrefShowPanelThermal    = @"ShowPanelThermal";
static NSString *const kPrefShowPanelNetwork    = @"ShowPanelNetwork";
static NSString *const kPrefShowPanelPower      = @"ShowPanelPower";
static NSString *const kPrefShowPanelBootSwitch = @"ShowPanelBootSwitch";
static NSString *const kPrefExpandAllDetails    = @"ExpandAllDetails";
static NSString *const kPrefRefreshIntervalSec  = @"RefreshIntervalSec";
static NSString *const kPrefAutoAlignEvenHeight = @"AutoAlignEvenWindowHeight";

typedef struct {
    BOOL showCpu;
    BOOL showMemory;
    BOOL showBarTemp;
    NSInteger barTempMode; // 0=SoC, 1=Skin, 2=Both
    BOOL showBarNetwork;
    BOOL showPower;
    BOOL showPowerOnBattery;
    BOOL barNetDualStacked;

    BOOL showPanelCompute;
    BOOL showPanelThermal;
    BOOL showPanelNetwork;
    BOOL showPanelPower;
    BOOL showPanelBootSwitch;
    BOOL expandAllDetails;
    BOOL autoAlignEvenHeight;
    double refreshIntervalSec;
} PianoStatusPrefs;

NS_ASSUME_NONNULL_END
