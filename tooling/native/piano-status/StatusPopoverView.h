// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple Control Center–style Bento popover view controller for PianoStatus:
// Dashboard Mode with Progressive Disclosure ("Expand All Parameters"),
// Thermal & Performance Tier Control, GPU zero-copy window aligner, and
// inline Customize Mode.
#import <AppKit/AppKit.h>
#import "StatusFormat.h"
#import "StatusPrefs.h"
#import "SystemMetrics.h"

NS_ASSUME_NONNULL_BEGIN

@class PianoStatusPopoverController;

@protocol PianoStatusPopoverDelegate <NSObject>
- (void)popoverDidUpdatePrefs:(PianoStatusPrefs)prefs;
- (void)popoverDidResetDefaultPrefs;
- (void)popoverRequestSelectThermalProfile:(NSString *)profile;
- (void)popoverRequestToggleAutoAlign;
- (void)popoverRequestShowAdminMenuFromView:(NSView *)anchorView;
- (void)popoverRequestSwitchOS:(NSString *)target;
- (void)popoverRequestCancelPendingSwitch;
- (void)popoverRequestChargeConfigEnabled:(BOOL)enabled
                                     stop:(uint32_t)stop
                                   resume:(uint32_t)resume
                                     mode:(uint32_t)mode
                           inhibitSeconds:(uint32_t)inhibitSec
                                     save:(BOOL)save;
@end

@interface PianoStatusPopoverController : NSViewController

@property (nonatomic, weak, nullable) id<PianoStatusPopoverDelegate> delegate;
@property (nonatomic, weak, nullable) NSPopover *owningPopover;
@property (nonatomic, assign, getter=isCustomizeMode) BOOL customizeMode;
@property (nonatomic, assign) BOOL expandAllDetails;

- (instancetype)initWithAppVersion:(NSString *)appVersion
                        macOSLabel:(NSString *)macOSLabel
                       commitShort:(nullable NSString *)commitShort
                             prefs:(PianoStatusPrefs)prefs;

- (void)setPrefs:(PianoStatusPrefs)prefs;

- (void)updateWithCpu:(PianoCpuSample)cpu
         cpuSparkline:(const double *)cpuHistory
             cpuCount:(unsigned)cpuCount
               memory:(PianoMemSample)mem
              thermal:(PianoThermalSample)thermal
              details:(PianoMenuDetails)details
              network:(PianoNetSample)net
          rxSparkline:(const double *)rxHistory
          txSparkline:(const double *)txHistory
             netCount:(unsigned)netCount
                power:(PianoPowerSample)power
         thermalState:(NSProcessInfoThermalState)thermalState
            axTrusted:(BOOL)axTrusted
   alignedWindowCount:(NSUInteger)alignedWindowCount;

- (void)updateBootSwitchHaveWindows:(BOOL)haveWindows
                        haveAndroid:(BOOL)haveAndroid
                        pendingNext:(nullable NSString *)pendingNext;

@end

NS_ASSUME_NONNULL_END
