// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoStatus: Apple Control Center-style Bento menu bar status & thermal
// controller for Xiaomi Pad 8 Pro (piano, SM8750, macOS 27.3 Stage 2).
// Combines OnePlus Pad 2 Pro PianoStatus UI/telemetry with PianoThermalBar
// thermal tier control & AXUIElement even-window-height GPU zero-copy aligner.
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <IOKit/ps/IOPowerSources.h>
#import <QuartzCore/QuartzCore.h>
#import "BootSwitch.h"
#import "MenuBarRenderer.h"
#import "StatusFormat.h"
#import "StatusPopoverView.h"
#import "StatusPrefs.h"
#import "SystemMetrics.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>

static NSString *L(NSString *key) {
    return NSLocalizedString(key, nil);
}

static NSString *shortMacOSVersion(void) {
    NSOperatingSystemVersion v = [NSProcessInfo processInfo].operatingSystemVersion;
    NSString *num = v.patchVersion
        ? [NSString stringWithFormat:@"%ld.%ld.%ld", (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion]
        : [NSString stringWithFormat:@"%ld.%ld", (long)v.majorVersion, (long)v.minorVersion];
    return [@"macOS " stringByAppendingString:num];
}

static NSString *localizedTargetName(NSString *target) {
    NSString *lower = target.lowercaseString;
    if ([lower isEqualToString:@"windows"]) return L(@"switch.target.windows");
    if ([lower isEqualToString:@"android"]) return L(@"switch.target.android");
    if ([lower isEqualToString:@"macos"]) return L(@"switch.target.macos");
    return target;
}

static PianoStatusPrefs defaultStatusPrefs(void) {
    PianoStatusPrefs p;
    p.showCpu = YES;
    p.showMemory = YES;
    p.showBarTemp = YES;
    p.barTempMode = 1; // Skin (shell temperature)
    p.showBarNetwork = YES;
    p.showPower = YES;
    p.showPowerOnBattery = NO;
    p.barNetDualStacked = NO;
    p.showPanelCompute = YES;
    p.showPanelThermal = YES;
    p.showPanelNetwork = YES;
    p.showPanelPower = YES;
    p.showPanelBootSwitch = YES;
    p.expandAllDetails = NO;
    p.autoAlignEvenHeight = YES;
    p.refreshIntervalSec = 2.0;
    return p;
}

static NSDictionary<NSString *, id> *defaultPrefsDictionary(void) {
    return @{
        kPrefShowCpu:             @YES,
        kPrefShowMemory:          @YES,
        kPrefShowBarTemp:         @YES,
        kPrefBarTempMode:         @(1),
        kPrefShowBarNetwork:      @YES,
        kPrefShowPower:           @YES,
        kPrefShowPowerOnBattery:  @NO,
        kPrefBarNetDualStacked:   @NO,
        kPrefShowPanelCompute:    @YES,
        kPrefShowPanelThermal:    @YES,
        kPrefShowPanelNetwork:    @YES,
        kPrefShowPanelPower:      @YES,
        kPrefShowPanelBootSwitch: @YES,
        kPrefExpandAllDetails:    @NO,
        kPrefAutoAlignEvenHeight: @YES,
        kPrefRefreshIntervalSec:  @(2.0),
    };
}

static PianoStatusPrefs loadStatusPrefs(NSUserDefaults *d) {
    PianoStatusPrefs p;
    p.showCpu = [d boolForKey:kPrefShowCpu];
    p.showMemory = [d boolForKey:kPrefShowMemory];
    p.showBarTemp = [d boolForKey:kPrefShowBarTemp];
    p.barTempMode = [d integerForKey:kPrefBarTempMode];
    if (p.barTempMode < 0 || p.barTempMode > 2) p.barTempMode = 1;
    p.showBarNetwork = [d boolForKey:kPrefShowBarNetwork];
    p.showPower = [d boolForKey:kPrefShowPower];
    p.showPowerOnBattery = [d boolForKey:kPrefShowPowerOnBattery];
    p.barNetDualStacked = [d boolForKey:kPrefBarNetDualStacked];
    p.showPanelCompute = [d boolForKey:kPrefShowPanelCompute];
    p.showPanelThermal = [d boolForKey:kPrefShowPanelThermal];
    p.showPanelNetwork = [d boolForKey:kPrefShowPanelNetwork];
    p.showPanelPower = [d boolForKey:kPrefShowPanelPower];
    p.showPanelBootSwitch = [d boolForKey:kPrefShowPanelBootSwitch];
    p.expandAllDetails = [d boolForKey:kPrefExpandAllDetails];
    p.autoAlignEvenHeight = [d boolForKey:kPrefAutoAlignEvenHeight];
    p.refreshIntervalSec = piano_clamp_refresh_interval([d doubleForKey:kPrefRefreshIntervalSec]);
    return p;
}

static void saveStatusPrefs(NSUserDefaults *d, PianoStatusPrefs p) {
    [d setBool:p.showCpu forKey:kPrefShowCpu];
    [d setBool:p.showMemory forKey:kPrefShowMemory];
    [d setBool:p.showBarTemp forKey:kPrefShowBarTemp];
    [d setInteger:p.barTempMode forKey:kPrefBarTempMode];
    [d setBool:p.showBarNetwork forKey:kPrefShowBarNetwork];
    [d setBool:p.showPower forKey:kPrefShowPower];
    [d setBool:p.showPowerOnBattery forKey:kPrefShowPowerOnBattery];
    [d setBool:p.barNetDualStacked forKey:kPrefBarNetDualStacked];
    [d setBool:p.showPanelCompute forKey:kPrefShowPanelCompute];
    [d setBool:p.showPanelThermal forKey:kPrefShowPanelThermal];
    [d setBool:p.showPanelNetwork forKey:kPrefShowPanelNetwork];
    [d setBool:p.showPanelPower forKey:kPrefShowPanelPower];
    [d setBool:p.showPanelBootSwitch forKey:kPrefShowPanelBootSwitch];
    [d setBool:p.expandAllDetails forKey:kPrefExpandAllDetails];
    [d setBool:p.autoAlignEvenHeight forKey:kPrefAutoAlignEvenHeight];
    [d setDouble:piano_clamp_refresh_interval(p.refreshIntervalSec) forKey:kPrefRefreshIntervalSec];
}

static void limitedPowerCallback(void *context);
static void *kAppearanceKVOContext = &kAppearanceKVOContext;

@interface PianoStatusApp : NSObject <NSApplicationDelegate, NSPopoverDelegate, PianoStatusPopoverDelegate>
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSPopover *popover;
@property (nonatomic, strong) NSMenu *adminMenu;
@end

@implementation PianoStatusApp {
    PianoMetricsCollector *_metrics;
    PianoMenuBarRenderer *_barRenderer;
    PianoStatusPopoverController *_popoverController;
    NSString *_appVersion;
    NSString *_commitShort;

    PianoStatusPrefs _prefs;
    NSString *_lastBarSignature;
    CALayer *_barContentLayer;
    PianoBarLayerState _barState;
    NSAppearanceName _lastAppearanceName;
    NSStatusBarButton *_observedButton;

    PianoCpuSample _cpu;
    PianoMemSample _mem;
    PianoThermalSample _thermal;
    PianoNetSample _net;
    PianoMenuDetails _details;
    PianoPowerSample _power;
    double _barSmoothPowerMw;
    BOOL _barSmoothOnline;
    NSProcessInfoThermalState _thermalState;

    double _cpuHistory[kPianoSparklineCap];
    unsigned _cpuHistoryCount;
    double _rxHistory[kPianoSparklineCap];
    double _txHistory[kPianoSparklineCap];
    unsigned _netHistoryCount;

    NSUInteger _alignedWindowCount;

    BOOL _popoverOpen;
    BOOL _screenAsleep;
    BOOL _sessionActive;
    uint64_t _lastPopoverCloseTick;
    NSTimer *_idleTimer;
    double _idleTimerInterval;
    NSTimer *_popoverTimer;
    CFRunLoopSourceRef _limitedPowerSource;

    NSMenuItem *_customizeMenuItem;
    NSMenuItem *_autoAlignMenuItem;
    NSMenuItem *_aboutMenuItem;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    [defaults registerDefaults:defaultPrefsDictionary()];
    _prefs = loadStatusPrefs(defaults);

    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    _sessionActive = session ? [session[(__bridge NSString *)kCGSessionOnConsoleKey] boolValue] : YES;
    _screenAsleep = CGDisplayIsAsleep(CGMainDisplayID());

    _metrics = [[PianoMetricsCollector alloc] init];
    _barRenderer = [[PianoMenuBarRenderer alloc] init];
    _appVersion = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"0.7.6.1";
    _commitShort = nil;
    NSString *verFile = [NSString stringWithContentsOfFile:@"/Library/Application Support/piano-status/VERSION"
                                                  encoding:NSUTF8StringEncoding
                                                     error:nil];
    if (verFile.length > 0) {
        NSString *trimmed = [verFile stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (trimmed.length > 0 && trimmed.length <= 24) {
            _appVersion = [trimmed hasPrefix:@"v"] ? [trimmed substringFromIndex:1] : trimmed;
        }
    }
    _thermalState = [NSProcessInfo processInfo].thermalState;

    [self buildStatusBarAndPopover];
    [self buildAdminMenu];

    NSNotificationCenter *ws = [NSWorkspace sharedWorkspace].notificationCenter;
    [ws addObserver:self selector:@selector(onScreenSleep:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onScreenWake:) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onWillSleep:) name:NSWorkspaceWillSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onDidWake:) name:NSWorkspaceDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionResign:) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionBecome:) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
    [ws addObserver:self selector:@selector(onAppEvent:) name:NSWorkspaceDidActivateApplicationNotification object:nil];
    [ws addObserver:self selector:@selector(onAppEvent:) name:NSWorkspaceDidLaunchApplicationNotification object:nil];

    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onThermalChange:)
                                                 name:NSProcessInfoThermalStateDidChangeNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onScreenParametersChange:)
                                                 name:NSApplicationDidChangeScreenParametersNotification
                                               object:nil];

    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _thermal = [_metrics sampleThermal];
    _net = [_metrics sampleNetwork];
    _power = [_metrics readPowerFull:NO];
    [self pushNetSparklineSample];
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];

    if (_prefs.autoAlignEvenHeight && AXIsProcessTrusted()) {
        [self alignRunningAppsOnce];
    }
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    [self stopAllTimersAndPowerSources];
    if (_observedButton) {
        [_observedButton removeObserver:self forKeyPath:@"effectiveAppearance" context:kAppearanceKVOContext];
        _observedButton = nil;
    }
    [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)buildStatusBarAndPopover {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSStatusBarButton *btn = self.statusItem.button;
    btn.title = @"";
    btn.imagePosition = NSImageOnly;
    if (btn) {
        btn.wantsLayer = YES;
        _barContentLayer = [CALayer layer];
        _barContentLayer.contentsGravity = kCAGravityCenter;
        _barContentLayer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        _barContentLayer.frame = btn.bounds;
        [btn.layer addSublayer:_barContentLayer];
        [btn addObserver:self forKeyPath:@"effectiveAppearance" options:0 context:kAppearanceKVOContext];
        _observedButton = btn;
    }
    btn.target = self;
    btn.action = @selector(togglePopover:);
    [btn sendActionOn:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown)];

    _popoverController = [[PianoStatusPopoverController alloc] initWithAppVersion:_appVersion
                                                                       macOSLabel:shortMacOSVersion()
                                                                      commitShort:_commitShort
                                                                            prefs:_prefs];
    _popoverController.delegate = self;

    self.popover = [[NSPopover alloc] init];
    self.popover.behavior = NSPopoverBehaviorTransient;
    self.popover.animates = YES;
    self.popover.delegate = self;
    _popoverController.owningPopover = self.popover;
    self.popover.contentViewController = _popoverController;
    // Preload view so preferredContentSize and popover.contentSize are finalized before first show.
    (void)_popoverController.view;
}

- (void)buildAdminMenu {
    self.adminMenu = [[NSMenu alloc] initWithTitle:@""];
    self.adminMenu.autoenablesItems = NO;

    _customizeMenuItem = [[NSMenuItem alloc] initWithTitle:L(@"admin.customize")
                                                    action:@selector(openCustomizeFromMenu:)
                                             keyEquivalent:@""];
    _customizeMenuItem.target = self;
    [self.adminMenu addItem:_customizeMenuItem];

    _autoAlignMenuItem = [[NSMenuItem alloc] initWithTitle:L(@"admin.autoAlign")
                                                    action:@selector(toggleAutoAlignFromMenu:)
                                             keyEquivalent:@""];
    _autoAlignMenuItem.target = self;
    [self.adminMenu addItem:_autoAlignMenuItem];

    _aboutMenuItem = [[NSMenuItem alloc] initWithTitle:L(@"about.menu")
                                                action:@selector(showAbout:)
                                         keyEquivalent:@""];
    _aboutMenuItem.target = self;
    [self.adminMenu addItem:_aboutMenuItem];

    [self.adminMenu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:L(@"app.quit")
                                                      action:@selector(quitApp:)
                                               keyEquivalent:@"q"];
    quitItem.target = self;
    [self.adminMenu addItem:quitItem];
}

#pragma mark - AXUIElement Even-Window-Height GPU Zero-Copy Aligner

- (void)alignWindowsForPID:(pid_t)pid {
    if (!_prefs.autoAlignEvenHeight || pid <= 0 || !AXIsProcessTrusted()) return;
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) return;
    CFTypeRef windowsRef = NULL;
    if (AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, &windowsRef) == kAXErrorSuccess && windowsRef) {
        if (CFGetTypeID(windowsRef) == CFArrayGetTypeID()) {
            CFArrayRef wins = (CFArrayRef)windowsRef;
            CFIndex count = CFArrayGetCount(wins);
            CGFloat maxScreenH = 1068.0;
            NSScreen *mainScreen = [NSScreen mainScreen];
            if (mainScreen) maxScreenH = mainScreen.frame.size.height;
            for (CFIndex i = 0; i < count; i++) {
                AXUIElementRef win = (AXUIElementRef)CFArrayGetValueAtIndex(wins, i);
                CFTypeRef fsRef = NULL;
                if (AXUIElementCopyAttributeValue(win, CFSTR("AXFullScreen"), &fsRef) == kAXErrorSuccess && fsRef) {
                    BOOL isFS = (CFGetTypeID(fsRef) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)fsRef));
                    CFRelease(fsRef);
                    if (isFS) continue;
                }
                CFTypeRef sizeRef = NULL;
                if (AXUIElementCopyAttributeValue(win, kAXSizeAttribute, &sizeRef) == kAXErrorSuccess && sizeRef) {
                    CGSize sz = CGSizeZero;
                    if (AXValueGetType((AXValueRef)sizeRef) == kAXValueTypeCGSize &&
                        AXValueGetValue((AXValueRef)sizeRef, kAXValueTypeCGSize, &sz)) {
                        long ih = lround(sz.height);
                        if (ih >= 200 && (ih & 1) == 1) {
                            CGSize next = sz;
                            next.height = (ih + 1 <= (long)maxScreenH) ? (CGFloat)(ih + 1) : (CGFloat)(ih - 1);
                            AXValueRef nextVal = AXValueCreate(kAXValueTypeCGSize, &next);
                            if (nextVal) {
                                if (AXUIElementSetAttributeValue(win, kAXSizeAttribute, nextVal) == kAXErrorSuccess) {
                                    _alignedWindowCount++;
                                }
                                CFRelease(nextVal);
                            }
                        }
                    }
                    CFRelease(sizeRef);
                }
            }
        }
        CFRelease(windowsRef);
    }
    CFRelease(app);
}

- (void)alignRunningAppsOnce {
    if (!_prefs.autoAlignEvenHeight || !AXIsProcessTrusted()) return;
    for (NSRunningApplication *app in [[NSWorkspace sharedWorkspace] runningApplications]) {
        if (app.activationPolicy == NSApplicationActivationPolicyRegular) {
            [self alignWindowsForPID:app.processIdentifier];
        }
    }
}

- (void)onAppEvent:(NSNotification *)note {
    if (!_prefs.autoAlignEvenHeight || !AXIsProcessTrusted()) return;
    NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
    if (!app || app.activationPolicy != NSApplicationActivationPolicyRegular) return;
    pid_t pid = app.processIdentifier;
    [self alignWindowsForPID:pid];
    if ([note.name isEqualToString:NSWorkspaceDidLaunchApplicationNotification]) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [self alignWindowsForPID:pid];
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(4.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [self alignWindowsForPID:pid];
        });
    }
}

#pragma mark - Sparklines & Bar Image

- (void)pushCpuSparklineSample {
    if (!_cpu.valid) return;
    piano_sparkline_push(_cpuHistory, kPianoSparklineCap, &_cpuHistoryCount,
                         piano_clamp_percent(_cpu.totalPercent));
}

- (void)pushNetSparklineSample {
    if (!_net.valid) return;
    unsigned rxCount = _netHistoryCount;
    unsigned txCount = _netHistoryCount;
    piano_sparkline_push(_rxHistory, kPianoSparklineCap, &rxCount, (double)_net.rxBytesPerSec);
    piano_sparkline_push(_txHistory, kPianoSparklineCap, &txCount, (double)_net.txBytesPerSec);
    _netHistoryCount = rxCount;
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
    if (context == kAppearanceKVOContext) {
        __weak typeof(self) weakSelf = self;
        dispatch_async(dispatch_get_main_queue(), ^{
            PianoStatusApp *strongSelf = weakSelf;
            if (!strongSelf || [strongSelf isSuspended]) return;
            [strongSelf updateStatusBarImage];
        });
        return;
    }
    [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
}

- (void)onScreenParametersChange:(NSNotification *)notification {
    (void)notification;
    if ([self isSuspended]) return;
    [self updateStatusBarImage];
}

- (PianoPowerSample)smoothedPowerForBar {
    PianoPowerSample p = _power;
    if (!p.valid) {
        _barSmoothPowerMw = 0.0;
        return p;
    }
    double rawMw = p.online ? (double)p.systemPowerInMw
                            : (double)(p.systemLoadMw > 0 ? p.systemLoadMw
                                                          : (p.batteryPowerMw < 0 ? -p.batteryPowerMw : p.batteryPowerMw));
    if (p.online != _barSmoothOnline || _barSmoothPowerMw <= 0.0 || fabs(rawMw - _barSmoothPowerMw) >= 6000.0) {
        _barSmoothPowerMw = rawMw;
        _barSmoothOnline = p.online;
    } else {
        _barSmoothPowerMw = 0.35 * rawMw + 0.65 * _barSmoothPowerMw;
    }
    if (p.online && p.systemPowerInMw > 0) {
        p.systemPowerInMw = (uint64_t)llround(_barSmoothPowerMw);
    } else if (!p.online && p.systemLoadMw > 0) {
        p.systemLoadMw = (uint64_t)llround(_barSmoothPowerMw);
    }
    return p;
}

- (void)updateStatusBarImage {
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn || !_barContentLayer) return;

    PianoPowerSample barPower = [self smoothedPowerForBar];
    NSString *sig = [_barRenderer signatureForPrefs:_prefs
                                                cpu:_cpu
                                             memory:_mem
                                            thermal:_thermal
                                            network:_net
                                              power:barPower];
    NSAppearance *appearance = btn.effectiveAppearance ?: [NSAppearance currentDrawingAppearance];
    NSAppearanceName appearanceName = appearance.name ?: @"";
    CGFloat scale = btn.window.backingScaleFactor;
    if (scale < 1.0) scale = [NSScreen mainScreen].backingScaleFactor;
    if (scale < 1.0) scale = 1.0;

    if (!piano_bar_should_render(&_barState,
                                 [sig isEqualToString:_lastBarSignature],
                                 [appearanceName isEqualToString:_lastAppearanceName],
                                 scale)) {
        return;
    }

    CGFloat newWidth = 0.0;
    CGImageRef cgImg = [_barRenderer createBarCGImageForPrefs:_prefs
                                                          cpu:_cpu
                                                       memory:_mem
                                                      thermal:_thermal
                                                      network:_net
                                                        power:barPower
                                                   appearance:appearance
                                                        scale:scale
                                                     outWidth:&newWidth];
    if (!cgImg) return;

    _lastBarSignature = sig;
    _lastAppearanceName = [appearanceName copy];

    if (piano_bar_commit_needs_resize(&_barState, newWidth, scale)) {
        self.statusItem.length = newWidth;
    }

    CGFloat btnH = btn.bounds.size.height > 0.0 ? btn.bounds.size.height : 22.0;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _barContentLayer.frame = CGRectMake(0.0, 0.0, newWidth, btnH);
    _barContentLayer.contentsScale = scale;
    _barContentLayer.contents = (__bridge id)cgImg;
    [CATransaction commit];
    CGImageRelease(cgImg);
}

- (void)refreshPopoverTelemetry {
    [_popoverController updateWithCpu:_cpu
                         cpuSparkline:_cpuHistory
                             cpuCount:_cpuHistoryCount
                               memory:_mem
                              thermal:_thermal
                              details:_details
                              network:_net
                          rxSparkline:_rxHistory
                          txSparkline:_txHistory
                             netCount:_netHistoryCount
                                power:_power
                         thermalState:_thermalState
                            axTrusted:AXIsProcessTrusted()
                   alignedWindowCount:_alignedWindowCount];
}

- (void)refreshPopoverBootSwitch {
    [_popoverController updateBootSwitchHaveWindows:pianoHaveWindows()
                                        haveAndroid:pianoHaveAndroid()
                                        pendingNext:pianoPendingNext()];
}

#pragma mark - Timers, Power Sources, and Zero-Wakeup Sleep Lifecycle

- (BOOL)isSuspended {
    return _screenAsleep || !_sessionActive;
}

- (void)attachLimitedPowerSource {
    if (_limitedPowerSource) return;
    _limitedPowerSource = IOPSCreateLimitedPowerNotification(limitedPowerCallback, (__bridge void *)self);
    if (_limitedPowerSource) {
        CFRunLoopAddSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    }
}

- (void)detachLimitedPowerSource {
    if (!_limitedPowerSource) return;
    CFRunLoopRemoveSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    CFRelease(_limitedPowerSource);
    _limitedPowerSource = NULL;
}

- (void)stopAllTimersAndPowerSources {
    [_idleTimer invalidate];
    _idleTimer = nil;
    _idleTimerInterval = 0.0;
    [_popoverTimer invalidate];
    _popoverTimer = nil;
    [self detachLimitedPowerSource];
}

- (void)updateActiveSubscriptions {
    if ([self isSuspended]) {
        if (self.popover.shown) [self.popover performClose:nil];
        [self stopAllTimersAndPowerSources];
        return;
    }

    [self attachLimitedPowerSource];

    if (_popoverOpen) {
        [_idleTimer invalidate];
        _idleTimer = nil;
        _idleTimerInterval = 0.0;

        double baseIv = piano_clamp_refresh_interval(_prefs.refreshIntervalSec);
        double openIv = baseIv < 1.0 ? baseIv : 1.0;
        if (!_popoverTimer) {
            _popoverTimer = [NSTimer timerWithTimeInterval:openIv
                                                    target:self
                                                  selector:@selector(tickPopoverOpen:)
                                                  userInfo:nil
                                                   repeats:YES];
            _popoverTimer.tolerance = 0.1 * openIv;
            [[NSRunLoop mainRunLoop] addTimer:_popoverTimer forMode:NSRunLoopCommonModes];
        }
        return;
    }

    [_popoverTimer invalidate];
    _popoverTimer = nil;

    BOOL showPowerInBar = _prefs.showPower && (_power.online || _prefs.showPowerOnBattery);
    BOOL needIdleTimer = _prefs.showCpu || _prefs.showMemory || _prefs.showBarTemp || _prefs.showBarNetwork || showPowerInBar;
    double desiredIv = piano_clamp_refresh_interval(_prefs.refreshIntervalSec);

    if (needIdleTimer) {
        if (_idleTimer && fabs(_idleTimerInterval - desiredIv) > 0.05) {
            [_idleTimer invalidate];
            _idleTimer = nil;
        }
        if (!_idleTimer) {
            _idleTimerInterval = desiredIv;
            _idleTimer = [NSTimer timerWithTimeInterval:desiredIv
                                                 target:self
                                               selector:@selector(tickIdle:)
                                               userInfo:nil
                                                repeats:YES];
            _idleTimer.tolerance = 0.25 * desiredIv;
            [[NSRunLoop mainRunLoop] addTimer:_idleTimer forMode:NSDefaultRunLoopMode];
        }
    } else if (_idleTimer) {
        [_idleTimer invalidate];
        _idleTimer = nil;
        _idleTimerInterval = 0.0;
    }
}

- (void)onScreenSleep:(NSNotification *)n   { (void)n; _screenAsleep = YES; [self updateActiveSubscriptions]; }
- (void)onWillSleep:(NSNotification *)n     { (void)n; _screenAsleep = YES; [self updateActiveSubscriptions]; }
- (void)onScreenWake:(NSNotification *)n    { (void)n; _screenAsleep = NO; [self resumeAfterWake]; }
- (void)onDidWake:(NSNotification *)n       { (void)n; _screenAsleep = NO; [self resumeAfterWake]; }
- (void)onSessionResign:(NSNotification *)n { (void)n; _sessionActive = NO; [self updateActiveSubscriptions]; }
- (void)onSessionBecome:(NSNotification *)n { (void)n; _sessionActive = YES; [self resumeAfterWake]; }

- (void)resumeAfterWake {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_popoverOpen];
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _thermal = [_metrics sampleThermal];
    _net = [_metrics sampleNetwork];
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];
    if (_popoverOpen) {
        _details = [_metrics sampleMenuDetailsForPrimaryInterface:_net.primaryInterface thermal:_thermal];
        [self refreshPopoverTelemetry];
        [self refreshPopoverBootSwitch];
    }
}

- (void)onThermalChange:(NSNotification *)n {
    (void)n;
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        PianoStatusApp *s = weakSelf;
        if (!s) return;
        s->_thermalState = [NSProcessInfo processInfo].thermalState;
        if (s->_popoverOpen) [s refreshPopoverTelemetry];
    });
}

- (void)handleLimitedPowerEvent {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_popoverOpen];
    [self updateActiveSubscriptions];
    [self updateStatusBarImage];
    if (_popoverOpen) [self refreshPopoverTelemetry];
}

- (void)tickIdle:(NSTimer *)timer {
    (void)timer;
    if ([self isSuspended] || _popoverOpen) return;
    if (_prefs.showCpu) {
        _cpu = [_metrics sampleCpu];
        [self pushCpuSparklineSample];
    }
    if (_prefs.showMemory) {
        _mem = [_metrics sampleMemory];
    }
    if (_prefs.showBarTemp) {
        _thermal = [_metrics sampleThermal];
    }
    if (_prefs.showBarNetwork) {
        _net = [_metrics sampleNetwork];
        [self pushNetSparklineSample];
    }
    if (_prefs.showPower && (_power.online || _prefs.showPowerOnBattery)) {
        _power = [_metrics readPowerFull:NO];
    }
    [self updateStatusBarImage];
}

- (void)tickPopoverOpen:(NSTimer *)timer {
    (void)timer;
    if (!_popoverOpen || [self isSuspended]) return;
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _thermal = [_metrics sampleThermal];
    _net = [_metrics sampleNetwork];
    _details = [_metrics sampleMenuDetailsForPrimaryInterface:_net.primaryInterface thermal:_thermal];
    _power = [_metrics readPowerFull:YES];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];
    [self updateStatusBarImage];
    [self refreshPopoverTelemetry];
}

#pragma mark - Popover Opening & Delegate

- (void)togglePopover:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;

    self.popover.behavior = NSPopoverBehaviorTransient;

    NSEvent *ev = [NSApp currentEvent];
    BOOL isRightClick = ev && (ev.type == NSEventTypeRightMouseDown ||
                               ev.type == NSEventTypeRightMouseUp ||
                               ((ev.type == NSEventTypeLeftMouseDown || ev.type == NSEventTypeLeftMouseUp) &&
                                (ev.modifierFlags & NSEventModifierFlagControl)));
    if (isRightClick) {
        if (self.popover.shown) [self.popover performClose:nil];
        [self popoverRequestShowAdminMenuFromView:btn];
        return;
    }

    if (self.popover.shown) {
        [self.popover performClose:nil];
    } else {
        uint64_t nowTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (_lastPopoverCloseTick > 0 && nowTick >= _lastPopoverCloseTick &&
            (nowTick - _lastPopoverCloseTick) < 150000000ULL) {
            return;
        }
        [NSApp activateIgnoringOtherApps:YES];
        // Pre-populate telemetry before showRelativeToRect so preferredContentSize is final on frame 1
        _power = [_metrics readPowerFull:YES];
        [self refreshPopoverTelemetry];
        [self refreshPopoverBootSwitch];
        [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    }
}

- (void)popoverWillShow:(NSNotification *)notification {
    (void)notification;
    _popoverOpen = YES;
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _thermal = [_metrics sampleThermal];
    _net = [_metrics sampleNetwork];
    _details = [_metrics sampleMenuDetailsForPrimaryInterface:_net.primaryInterface thermal:_thermal];
    _power = [_metrics readPowerFull:YES];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];

    [self updateStatusBarImage];
    [self refreshPopoverTelemetry];
    [self refreshPopoverBootSwitch];
    [self updateActiveSubscriptions];
}

- (void)popoverDidClose:(NSNotification *)notification {
    (void)notification;
    _popoverOpen = NO;
    _lastPopoverCloseTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (_popoverController.isCustomizeMode) {
        _popoverController.customizeMode = NO;
    }
    [self updateActiveSubscriptions];
}

- (void)applyUpdatedPrefs:(PianoStatusPrefs)prefs {
    _prefs = prefs;
    _prefs.refreshIntervalSec = piano_clamp_refresh_interval(_prefs.refreshIntervalSec);
    saveStatusPrefs([NSUserDefaults standardUserDefaults], _prefs);

    if (_prefs.showCpu && !_cpu.valid) { _cpu = [_metrics sampleCpu]; [self pushCpuSparklineSample]; }
    if (_prefs.showMemory && !_mem.valid) { _mem = [_metrics sampleMemory]; }
    if (_prefs.showBarTemp && !_thermal.valid) { _thermal = [_metrics sampleThermal]; }
    if (_prefs.showBarNetwork && !_net.valid) { _net = [_metrics sampleNetwork]; [self pushNetSparklineSample]; }
    if (_prefs.showPower && (_power.online || _prefs.showPowerOnBattery)) { _power = [_metrics readPowerFull:_popoverOpen]; }

    _lastBarSignature = nil;
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];
}

- (void)popoverDidUpdatePrefs:(PianoStatusPrefs)prefs {
    [self applyUpdatedPrefs:prefs];
}

- (void)popoverDidResetDefaultPrefs {
    PianoStatusPrefs defs = defaultStatusPrefs();
    [_popoverController setPrefs:defs];
    [self applyUpdatedPrefs:defs];
}

- (void)popoverRequestSelectThermalProfile:(NSString *)profile {
    [PianoMetricsCollector writeThermalProfile:profile];
    _thermal = [_metrics sampleThermal];
    if (_popoverOpen) {
        _details = [_metrics sampleMenuDetailsForPrimaryInterface:_net.primaryInterface thermal:_thermal];
        [self refreshPopoverTelemetry];
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.2 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        self->_thermal = [self->_metrics sampleThermal];
        if (self->_popoverOpen) {
            self->_details = [self->_metrics sampleMenuDetailsForPrimaryInterface:self->_net.primaryInterface thermal:self->_thermal];
            [self refreshPopoverTelemetry];
        }
    });
}

- (void)popoverRequestToggleAutoAlign {
    if (!_prefs.autoAlignEvenHeight) {
        _prefs.autoAlignEvenHeight = YES;
        saveStatusPrefs([NSUserDefaults standardUserDefaults], _prefs);
        if (!AXIsProcessTrusted()) {
            NSDictionary *opts = @{ (__bridge id)kAXTrustedCheckOptionPrompt: @YES };
            AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
        } else {
            [self alignRunningAppsOnce];
        }
    } else if (!AXIsProcessTrusted()) {
        NSDictionary *opts = @{ (__bridge id)kAXTrustedCheckOptionPrompt: @YES };
        AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
    } else {
        _prefs.autoAlignEvenHeight = NO;
        saveStatusPrefs([NSUserDefaults standardUserDefaults], _prefs);
    }
    if (_popoverOpen) [self refreshPopoverTelemetry];
}

- (void)toggleAutoAlignFromMenu:(id)sender {
    (void)sender;
    [self popoverRequestToggleAutoAlign];
}

- (void)popoverRequestShowAdminMenuFromView:(NSView *)anchorView {
    BOOL trusted = AXIsProcessTrusted();
    if (_prefs.autoAlignEvenHeight && trusted) {
        _autoAlignMenuItem.state = NSControlStateValueOn;
        _autoAlignMenuItem.title = [NSString stringWithFormat:L(@"admin.autoAlignCount"), (unsigned long)_alignedWindowCount];
    } else if (_prefs.autoAlignEvenHeight && !trusted) {
        _autoAlignMenuItem.state = NSControlStateValueMixed;
        _autoAlignMenuItem.title = L(@"admin.autoAlignNeedAx");
    } else {
        _autoAlignMenuItem.state = NSControlStateValueOff;
        _autoAlignMenuItem.title = L(@"admin.autoAlign");
    }
    NSPoint pt = NSMakePoint(0.0, anchorView.bounds.size.height + 4.0);
    [self.adminMenu popUpMenuPositioningItem:nil atLocation:pt inView:anchorView];
}

- (void)popoverRequestSwitchOS:(NSString *)target {
    if (self.popover.shown) [self.popover performClose:nil];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = [NSString stringWithFormat:L(@"switch.confirmTitle"), localizedTargetName(target)];
    alert.informativeText = L(@"switch.confirmBody");
    [alert addButtonWithTitle:L(@"switch.confirmButton")];
    [alert addButtonWithTitle:L(@"switch.cancelButton")];

    [NSApp activateIgnoringOtherApps:YES];
    if ([alert runModal] != NSAlertFirstButtonReturn) return;

    NSString *err = nil;
    if (!pianoPerformSwitch(target, YES, &err)) {
        NSAlert *errAlert = [[NSAlert alloc] init];
        errAlert.alertStyle = NSAlertStyleWarning;
        errAlert.messageText = L(@"switch.errorTitle");
        errAlert.informativeText = err ?: @"";
        [errAlert runModal];
    }
}

- (void)popoverRequestCancelPendingSwitch {
    NSString *err = nil;
    if (!pianoPerformSwitch(@"none", NO, &err)) {
        if (self.popover.shown) [self.popover performClose:nil];
        NSAlert *errAlert = [[NSAlert alloc] init];
        errAlert.alertStyle = NSAlertStyleWarning;
        errAlert.messageText = L(@"switch.errorTitle");
        errAlert.informativeText = err ?: @"";
        [NSApp activateIgnoringOtherApps:YES];
        [errAlert runModal];
        return;
    }
    [self refreshPopoverBootSwitch];
}

- (void)popoverRequestChargeConfigEnabled:(BOOL)enabled
                                     stop:(uint32_t)stop
                                   resume:(uint32_t)resume
                                     mode:(uint32_t)mode
                           inhibitSeconds:(uint32_t)inhibitSec
                                     save:(BOOL)save {
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *err = nil;
        BOOL ok = [PianoMetricsCollector applyChargeConfigEnabled:enabled
                                                             stop:stop
                                                           resume:resume
                                                             mode:mode
                                                   inhibitSeconds:inhibitSec
                                                             save:save
                                                            error:&err];
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) s = weakSelf;
            if (!s) return;
            if (!ok) {
                NSAlert *errAlert = [[NSAlert alloc] init];
                errAlert.alertStyle = NSAlertStyleWarning;
                errAlert.messageText = @"充电策略切换失败";
                errAlert.informativeText = err ?: @"无法调用 piano-charge-config";
                [NSApp activateIgnoringOtherApps:YES];
                [errAlert runModal];
            }
            s->_power = [s->_metrics readPowerFull:YES];
            s->_lastBarSignature = nil;
            [s updateStatusBarImage];
            if (s->_popoverOpen) {
                [s refreshPopoverTelemetry];
            }
        });
    });
}

- (void)openCustomizeFromMenu:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;
    _popoverController.customizeMode = YES;
    if (!self.popover.shown) {
        [NSApp activateIgnoringOtherApps:YES];
        // Pre-populate telemetry before showRelativeToRect so preferredContentSize is final on frame 1
        _power = [_metrics readPowerFull:YES];
        [self refreshPopoverTelemetry];
        [self refreshPopoverBootSwitch];
        [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    }
}

- (void)showAbout:(id)sender {
    (void)sender;
    if (self.popover.shown) [self.popover performClose:nil];
    NSMutableParagraphStyle *center = [[NSMutableParagraphStyle alloc] init];
    center.alignment = NSTextAlignmentCenter;
    center.lineSpacing = 3.0;
    NSDictionary *base = @{
        NSFontAttributeName: [NSFont systemFontOfSize:11.5],
        NSForegroundColorAttributeName: [NSColor labelColor],
        NSParagraphStyleAttributeName: center,
    };
    NSAttributedString *credits = [[NSAttributedString alloc] initWithString:
        @"Xiaomi Pad 8 Pro (piano) · SM8750 · Native Metal V2\nBento UI 源自 yzddmr6/onepluspad-2pro-macos (BSD-2-Clause-Patent)\n集成温控档位切换与 Adreno 830 偶数窗高零拷贝对齐"
                                                                  attributes:base];
    NSDictionary<NSAboutPanelOptionKey, id> *opts = @{
        NSAboutPanelOptionApplicationName: @"PianoStatus",
        NSAboutPanelOptionApplicationVersion: _appVersion,
        NSAboutPanelOptionVersion: _commitShort ?: _appVersion,
        NSAboutPanelOptionCredits: credits,
    };
    [NSApp activateIgnoringOtherApps:YES];
    [NSApp orderFrontStandardAboutPanelWithOptions:opts];
}

- (void)quitApp:(id)sender {
    (void)sender;
    [NSApp terminate:nil];
}

@end

static void limitedPowerCallback(void *context) {
    PianoStatusApp *app = (__bridge PianoStatusApp *)context;
    [app handleLimitedPowerEvent];
}

int main(int argc, const char *argv[]) {
    (void)argc;
    (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        PianoStatusApp *delegate = [[PianoStatusApp alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
