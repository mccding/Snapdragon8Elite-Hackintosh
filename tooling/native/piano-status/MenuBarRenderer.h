// SPDX-License-Identifier: BSD-2-Clause-Patent
// Retina offscreen CGImage renderer for the PianoStatus menu bar item.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import "StatusPrefs.h"
#import "SystemMetrics.h"

NS_ASSUME_NONNULL_BEGIN

@interface PianoMenuBarRenderer : NSObject

- (instancetype)init;

- (NSString *)signatureForPrefs:(PianoStatusPrefs)prefs
                            cpu:(PianoCpuSample)cpu
                         memory:(PianoMemSample)mem
                        thermal:(PianoThermalSample)thermal
                        network:(PianoNetSample)net
                          power:(PianoPowerSample)power;

- (nullable CGImageRef)createBarCGImageForPrefs:(PianoStatusPrefs)prefs
                                            cpu:(PianoCpuSample)cpu
                                         memory:(PianoMemSample)mem
                                        thermal:(PianoThermalSample)thermal
                                        network:(PianoNetSample)net
                                          power:(PianoPowerSample)power
                                     appearance:(nullable NSAppearance *)appearance
                                          scale:(CGFloat)scale
                                       outWidth:(CGFloat *)outWidth CF_RETURNS_RETAINED;

@end

NS_ASSUME_NONNULL_END
