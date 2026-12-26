// SPDX-License-Identifier: BSD-2-Clause-Patent
// Retina offscreen CGImage renderer for the PianoStatus menu bar item
// (single-line SF Symbol metrics plus optional dual-row network throughput mode).
#import "MenuBarRenderer.h"
#import "StatusFormat.h"
#include <math.h>
#include <string.h>

static const CGFloat kBarHeight       = 22.0;
static const CGFloat kOuterMarginX    = 4.0;
static const CGFloat kItemGapX        = 11.0;
static const CGFloat kIconTextGapX    = 4.0;
static const CGFloat kNetDualColWidth = 64.0;

typedef NS_ENUM(NSInteger, PianoChargeTier) {
    PianoChargeTierNone = 0,
    PianoChargeTierSlow = 1,
    PianoChargeTierPdFast = 2,
    PianoChargeTierPpsSuper = 3,
};

static PianoChargeTier chargeTierForPower(PianoPowerSample power) {
    if (!power.online || power.healthHold) return PianoChargeTierNone;
    // Pure protocol-based tiering (never switch lightning icon on wattage or voltage fluctuations):
    // 1. PPS / MiPPS / SC8541 super fast charge (double solid lightning)
    if (power.cpSwitching ||
        power.pdProtocol == 2 ||
        power.hvPps ||
        power.mippsVerified ||
        power.effectiveType == 11 || power.effectiveType == 12 ||
        (power.chargePathName[0] != '\0' && strcasestr(power.chargePathName, "PPS") != NULL) ||
        (power.adapterDescription[0] != '\0' && strcasestr(power.adapterDescription, "PPS") != NULL)) {
        return PianoChargeTierPpsSuper;
    }
    // 2. USB PD Fixed / QC fast charge (single green solid lightning)
    if (power.pdProtocol == 1 ||
        power.pdActive ||
        power.hvQc ||
        power.effectiveType == 10 ||
        (power.effectiveType >= 5 && power.effectiveType <= 8) ||
        (power.chargePathName[0] != '\0' &&
         (strcasestr(power.chargePathName, "PD") != NULL ||
          strcasestr(power.chargePathName, "QC") != NULL)) ||
        (power.adapterDescription[0] != '\0' &&
         (strcasestr(power.adapterDescription, "PD") != NULL ||
          strcasestr(power.adapterDescription, "QC") != NULL))) {
        return PianoChargeTierPdFast;
    }
    // 3. Standard 5 V / USB slow charge (single yellow outline lightning)
    return PianoChargeTierSlow;
}

static uint64_t effectiveBarPowerMw(PianoPowerSample power) {
    if (power.online) {
        if (power.inputMw > 0) return power.inputMw;
        if (power.vbusMv >= 4000 && power.ibusMa > 0) {
            return (uint64_t)power.vbusMv * (uint64_t)power.ibusMa / 1000ULL;
        }
    }
    if (power.batteryMw != 0) {
        int64_t mw = power.batteryMw < 0 ? -(int64_t)power.batteryMw : (int64_t)power.batteryMw;
        return (uint64_t)mw;
    }
    if (power.voltageMv > 0 && power.amperageMa != 0) {
        int64_t ma = power.amperageMa < 0 ? -(int64_t)power.amperageMa : (int64_t)power.amperageMa;
        return (uint64_t)((int64_t)power.voltageMv * ma / 1000);
    }
    return 0;
}

static NSString *formatBarPowerString(PianoPowerSample power) {
    if (!power.valid) return @"--";
    uint64_t mw = effectiveBarPowerMw(power);
    if (mw > 0) {
        int deciwatts = (int)llround((double)mw / 100.0);
        if (deciwatts < 100) {
            return [NSString stringWithFormat:@"%.1f W", (double)deciwatts / 10.0];
        }
        return [NSString stringWithFormat:@"%d W", (deciwatts + 5) / 10];
    }
    return [NSString stringWithFormat:@"%d%%", power.percent];
}

static NSImage *makeBarSymbol(NSString *name, CGFloat ptSize, NSFontWeight weight, NSImageSymbolScale scale) {
    NSImageSymbolConfiguration *cfg =
        [NSImageSymbolConfiguration configurationWithPointSize:ptSize weight:weight scale:scale];
    NSImage *img = [[NSImage imageWithSystemSymbolName:name accessibilityDescription:nil]
                    imageWithSymbolConfiguration:cfg];
    img.template = YES;
    return img;
}

@implementation PianoMenuBarRenderer {
    NSFont *_barFont;
    NSFont *_netDualFont;
    NSImage *_cpuIcon;
    NSImage *_memIcon;
    NSImage *_netDownIcon;
    NSImage *_netUpIcon;
    NSImage *_boltIcon;
    NSImage *_boltFillIcon;
    NSImage *_fallbackGaugeIcon;
}

- (instancetype)init {
    self = [super init];
    if (!self) return nil;

    CGFloat barSize = [NSFont menuBarFontOfSize:0].pointSize;
    if (barSize <= 0.0) barSize = 13.0;
    _barFont = [NSFont monospacedDigitSystemFontOfSize:barSize weight:NSFontWeightRegular];
    _netDualFont = [NSFont monospacedDigitSystemFontOfSize:8.5 weight:NSFontWeightSemibold];

    _cpuIcon = makeBarSymbol(@"cpu", barSize, NSFontWeightRegular, NSImageSymbolScaleMedium);
    _memIcon = makeBarSymbol(@"square.stack.3d.up", barSize, NSFontWeightRegular, NSImageSymbolScaleMedium);
    _netDownIcon = makeBarSymbol(@"arrow.down", barSize - 1.5, NSFontWeightSemibold, NSImageSymbolScaleSmall);
    _netUpIcon = makeBarSymbol(@"arrow.up", barSize - 1.5, NSFontWeightSemibold, NSImageSymbolScaleSmall);
    _boltIcon = makeBarSymbol(@"bolt", barSize, NSFontWeightRegular, NSImageSymbolScaleMedium);
    _boltFillIcon = makeBarSymbol(@"bolt.fill", barSize, NSFontWeightMedium, NSImageSymbolScaleMedium);
    _fallbackGaugeIcon = makeBarSymbol(@"gauge.with.dots.needle.33percent",
                                       barSize, NSFontWeightRegular, NSImageSymbolScaleMedium);
    return self;
}

- (BOOL)shouldShowPowerForPrefs:(PianoStatusPrefs)prefs power:(PianoPowerSample)power {
    return prefs.showPower && (power.online || prefs.showPowerOnBattery);
}

- (NSString *)signatureForPrefs:(PianoStatusPrefs)prefs
                            cpu:(PianoCpuSample)cpu
                         memory:(PianoMemSample)mem
                        network:(PianoNetSample)net
                          power:(PianoPowerSample)power {
    char rxBuf[24] = "0 KB/s";
    char txBuf[24] = "0 KB/s";
    BOOL txDominant = NO;
    if (prefs.showBarNetwork && net.valid) {
        piano_format_net_rate(net.rxBytesPerSec, rxBuf, sizeof(rxBuf));
        piano_format_net_rate(net.txBytesPerSec, txBuf, sizeof(txBuf));
        txDominant = (net.txBytesPerSec > net.rxBytesPerSec && net.txBytesPerSec >= 1024ULL);
    }
    int cpuPct = (prefs.showCpu && cpu.valid) ? (int)llround(piano_clamp_percent(cpu.totalPercent)) : -1;
    int memPct = (prefs.showMemory && mem.valid) ? (int)llround(piano_clamp_percent(mem.usedPercent)) : -1;
    BOOL showPwr = [self shouldShowPowerForPrefs:prefs power:power];
    NSString *pwrVal = showPwr ? formatBarPowerString(power) : @"";
    PianoChargeTier tier = showPwr ? chargeTierForPower(power) : PianoChargeTierNone;

    return [NSString stringWithFormat:@"ND%d|C%d:%d|M%d:%d|N%d:%d:%s:%s|P%d:%d:%ld:%d:%@",
            prefs.barNetDualStacked ? 1 : 0,
            prefs.showCpu ? 1 : 0, cpuPct,
            prefs.showMemory ? 1 : 0, memPct,
            prefs.showBarNetwork ? 1 : 0, txDominant ? 1 : 0, rxBuf, txBuf,
            showPwr ? 1 : 0, showPwr && power.valid ? power.percent : -1,
            (long)tier, (showPwr && power.healthHold) ? 1 : 0, pwrVal];
}

static void drawTintedIcon(CGContextRef cgCtx, NSImage *icon, CGRect rect, CGColorRef fgColor) {
    CGContextSaveGState(cgCtx);
    CGContextBeginTransparencyLayerWithRect(cgCtx, rect, NULL);
    [icon drawInRect:NSRectFromCGRect(rect)
            fromRect:NSZeroRect
           operation:NSCompositingOperationSourceOver
            fraction:1.0
      respectFlipped:YES
               hints:nil];
    CGContextSetBlendMode(cgCtx, kCGBlendModeSourceIn);
    CGContextSetFillColorWithColor(cgCtx, fgColor);
    CGContextFillRect(cgCtx, rect);
    CGContextEndTransparencyLayer(cgCtx);
    CGContextRestoreGState(cgCtx);
}

static CGImageRef _Nullable createOffscreenBarImage(
    CGFloat width, CGFloat height, CGFloat scale, NSAppearance *_Nullable appearance,
    void (^drawBlock)(CGContextRef cgCtx, NSColor *fgColor)) {
    if (!isfinite(width) || !isfinite(height) || !isfinite(scale) ||
        width <= 0.0 || height <= 0.0 || scale < 1.0) return NULL;
    size_t pxW = (size_t)llround(width * scale);
    size_t pxH = (size_t)llround(height * scale);
    if (pxW == 0 || pxH == 0) return NULL;

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) return NULL;
    CGContextRef cgCtx = CGBitmapContextCreate(
        NULL, pxW, pxH, 8, 0, cs,
        (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Host);
    CGColorSpaceRelease(cs);
    if (!cgCtx) return NULL;

    // Match AppKit flipped:YES coordinates (origin at top-left in points).
    CGContextTranslateCTM(cgCtx, 0.0, (CGFloat)pxH);
    CGContextScaleCTM(cgCtx, scale, -scale);

    NSGraphicsContext *gc = [NSGraphicsContext graphicsContextWithCGContext:cgCtx flipped:YES];
    if (!gc) { CGContextRelease(cgCtx); return NULL; }
    NSGraphicsContext *prevGC = [NSGraphicsContext currentContext];
    [NSGraphicsContext setCurrentContext:gc];

    NSAppearance *effective = appearance ?: [NSAppearance currentDrawingAppearance];
    [effective performAsCurrentDrawingAppearance:^{ drawBlock(cgCtx, [NSColor labelColor]); }];

    [NSGraphicsContext setCurrentContext:prevGC];
    CGImageRef image = CGBitmapContextCreateImage(cgCtx);
    CGContextRelease(cgCtx);
    return image;
}

- (nullable CGImageRef)createBarCGImageForPrefs:(PianoStatusPrefs)prefs
                                            cpu:(PianoCpuSample)cpu
                                         memory:(PianoMemSample)mem
                                        network:(PianoNetSample)net
                                          power:(PianoPowerSample)power
                                     appearance:(nullable NSAppearance *)appearance
                                          scale:(CGFloat)scale
                                       outWidth:(CGFloat *)outWidth {
    BOOL showPowerNow = [self shouldShowPowerForPrefs:prefs power:power];
    BOOL anyItem = prefs.showCpu || prefs.showMemory || prefs.showBarNetwork || showPowerNow;
    if (!anyItem) {
        if (_fallbackGaugeIcon) {
            NSSize isz = _fallbackGaugeIcon.size;
            CGFloat totalWidth = ceil(isz.width) + 2.0 * kOuterMarginX;
            if (outWidth) *outWidth = totalWidth;
            NSImage *icon = _fallbackGaugeIcon;
            return createOffscreenBarImage(totalWidth, kBarHeight, scale, appearance,
                                           ^(CGContextRef cgCtx, NSColor *fgColor) {
                CGFloat ix = (totalWidth - isz.width) * 0.5;
                CGFloat iy = (kBarHeight - isz.height) * 0.5;
                drawTintedIcon(cgCtx, icon, CGRectMake(ix, iy, isz.width, isz.height), fgColor.CGColor);
            });
        }
        CGFloat totalWidth = 18.0;
        if (outWidth) *outWidth = totalWidth;
        return createOffscreenBarImage(totalWidth, kBarHeight, scale, appearance,
                                       ^(CGContextRef cgCtx, NSColor *fgColor) {
            (void)cgCtx;
            NSBezierPath *p = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(5.0, 7.0, 8.0, 8.0)];
            [fgColor setFill];
            [p fill];
        });
    }

    char rxBuf[24] = "0 KB/s";
    char txBuf[24] = "0 KB/s";
    BOOL txDominant = NO;
    if (net.valid) {
        piano_format_net_rate(net.rxBytesPerSec, rxBuf, sizeof(rxBuf));
        piano_format_net_rate(net.txBytesPerSec, txBuf, sizeof(txBuf));
        txDominant = (net.txBytesPerSec > net.rxBytesPerSec && net.txBytesPerSec >= 1024ULL);
    }
    NSString *rxText = [NSString stringWithUTF8String:rxBuf];
    NSString *txText = [NSString stringWithUTF8String:txBuf];
    NSString *singleNetText = txDominant ? txText : rxText;
    NSImage *netIcon = txDominant ? _netUpIcon : _netDownIcon;

    NSString *cpuStr = cpu.valid
        ? [NSString stringWithFormat:@"%d%%", (int)llround(piano_clamp_percent(cpu.totalPercent))]
        : @"--";
    NSString *memStr = mem.valid
        ? [NSString stringWithFormat:@"%d%%", (int)llround(piano_clamp_percent(mem.usedPercent))]
        : @"--";
    NSString *pwrStr = formatBarPowerString(power);
    NSImage *pwrIcon = _boltIcon;

    NSDictionary<NSAttributedStringKey, id> *valAttrs = @{
        NSFontAttributeName: _barFont,
    };
    BOOL rxIdle = (strcmp(rxBuf, "0 KB/s") == 0);
    BOOL txIdle = (strcmp(txBuf, "0 KB/s") == 0);

    // Measure item slots cleanly so widths stay balanced without jumpy jitter.
    CGFloat cpuIconW = _cpuIcon ? ceil(_cpuIcon.size.width) : 0.0;
    CGFloat cpuValW = MAX(ceil([cpuStr sizeWithAttributes:valAttrs].width),
                          ceil([@"99%" sizeWithAttributes:valAttrs].width));
    CGFloat cpuSlotW = cpuIconW + (cpuIconW > 0.0 ? kIconTextGapX : 0.0) + cpuValW;

    CGFloat memIconW = _memIcon ? ceil(_memIcon.size.width) : 0.0;
    CGFloat memValW = MAX(ceil([memStr sizeWithAttributes:valAttrs].width),
                          ceil([@"99%" sizeWithAttributes:valAttrs].width));
    CGFloat memSlotW = memIconW + (memIconW > 0.0 ? kIconTextGapX : 0.0) + memValW;

    CGFloat netIconW = netIcon ? ceil(netIcon.size.width) : 0.0;
    CGFloat netSingleW = netIconW + (netIconW > 0.0 ? 3.0 : 0.0) +
                         MAX(ceil([singleNetText sizeWithAttributes:valAttrs].width),
                             ceil([@"0.0 MB/s" sizeWithAttributes:valAttrs].width));
    CGFloat netSlotW = prefs.barNetDualStacked ? kNetDualColWidth : netSingleW;

    BOOL showBatteryPill = showPowerNow && power.valid;
    PianoChargeTier chargeTier = chargeTierForPower(power);
    BOOL pwrCharging = power.online && !power.healthHold;
    CGFloat boltExtraW = (chargeTier == PianoChargeTierPpsSuper) ? 13.0 : (pwrCharging ? 7.5 : 0.0);
    CGFloat pwrIconW = showBatteryPill ? (26.0 + boltExtraW) : (pwrIcon ? ceil(pwrIcon.size.width) : 0.0);
    CGFloat pwrValW = MAX(ceil([pwrStr sizeWithAttributes:valAttrs].width),
                          ceil([@"9.9 W" sizeWithAttributes:valAttrs].width));
    CGFloat pwrSlotW = pwrIconW + (pwrIconW > 0.0 ? kIconTextGapX : 0.0) + pwrValW;

    CGFloat totalX = kOuterMarginX;
    unsigned cols = 0;
    if (prefs.showCpu)        { totalX += cpuSlotW; ++cols; }
    if (prefs.showMemory)     { if (cols++) totalX += kItemGapX; totalX += memSlotW; }
    if (prefs.showBarNetwork) { if (cols++) totalX += kItemGapX; totalX += netSlotW; }
    if (showPowerNow)         { if (cols++) totalX += kItemGapX; totalX += pwrSlotW; }
    CGFloat totalWidth = ceil(totalX + kOuterMarginX);
    if (outWidth) *outWidth = totalWidth;

    CGFloat lineH = [@"99%" sizeWithAttributes:valAttrs].height;
    CGFloat textY = (kBarHeight - lineH) * 0.5;

    NSImage *cpuImg = _cpuIcon;
    NSImage *memImg = _memIcon;
    NSFont *barFont = _barFont;
    NSFont *netDualFont = _netDualFont;

    return createOffscreenBarImage(totalWidth, kBarHeight, scale, appearance,
                                   ^(CGContextRef cgCtx, NSColor *fgColor) {
        CGColorRef fgCG = fgColor.CGColor;
        NSDictionary<NSAttributedStringKey, id> *drawAttrs =
            @{ NSFontAttributeName: barFont, NSForegroundColorAttributeName: fgColor };
        NSDictionary<NSAttributedStringKey, id> *netDualAttrs =
            @{ NSFontAttributeName: netDualFont, NSForegroundColorAttributeName: fgColor };
        NSDictionary<NSAttributedStringKey, id> *netDualIdleAttrs = @{
            NSFontAttributeName: netDualFont,
            NSForegroundColorAttributeName: [fgColor colorWithAlphaComponent:CGColorGetAlpha(fgCG) * 0.65],
        };

        CGFloat x = kOuterMarginX;
        unsigned drawn = 0;

        void (^drawIconText)(CGFloat, NSImage *, CGFloat, CGFloat, NSString *, CGFloat) =
            ^(CGFloat slotX, NSImage *icon, CGFloat iconW, CGFloat gap, NSString *val, CGFloat slotRight) {
                if (icon) {
                    NSSize isz = icon.size;
                    CGFloat iy = (kBarHeight - isz.height) * 0.5;
                    drawTintedIcon(cgCtx, icon, CGRectMake(slotX, iy, isz.width, isz.height), fgCG);
                }
                CGFloat vx = slotX + iconW + (icon ? gap : 0.0);
                NSSize vsz = [val sizeWithAttributes:drawAttrs];
                CGFloat rightEdge = MAX(vx + vsz.width, slotRight);
                [val drawAtPoint:NSMakePoint(rightEdge - vsz.width, textY) withAttributes:drawAttrs];
            };

        if (prefs.showCpu) {
            drawIconText(x, cpuImg, cpuIconW, kIconTextGapX, cpuStr, x + cpuSlotW);
            x += cpuSlotW;
            ++drawn;
        }
        if (prefs.showMemory) {
            if (drawn++) x += kItemGapX;
            drawIconText(x, memImg, memIconW, kIconTextGapX, memStr, x + memSlotW);
            x += memSlotW;
        }
        if (prefs.showBarNetwork) {
            if (drawn++) x += kItemGapX;
            if (prefs.barNetDualStacked) {
                CGFloat rightEdge = x + kNetDualColWidth;
                NSString *upLine = [NSString stringWithFormat:@"↑ %@", txText];
                NSString *dnLine = [NSString stringWithFormat:@"↓ %@", rxText];
                NSDictionary<NSAttributedStringKey, id> *upAttr = txIdle ? netDualIdleAttrs : netDualAttrs;
                NSDictionary<NSAttributedStringKey, id> *dnAttr = rxIdle ? netDualIdleAttrs : netDualAttrs;
                NSSize upSz = [upLine sizeWithAttributes:upAttr];
                NSSize dnSz = [dnLine sizeWithAttributes:dnAttr];
                [upLine drawAtPoint:NSMakePoint(rightEdge - upSz.width, 1.0) withAttributes:upAttr];
                [dnLine drawAtPoint:NSMakePoint(rightEdge - dnSz.width, 11.0) withAttributes:dnAttr];
            } else {
                drawIconText(x, netIcon, netIconW, 3.0, singleNetText, x + netSlotW);
            }
            x += netSlotW;
        }
        if (showPowerNow) {
            if (drawn++) x += kItemGapX;
            if (showBatteryPill) {
                int soc = MAX(0, MIN(100, power.percent));
                CGFloat bodyW = 22.5;
                CGFloat bodyH = 12.0;
                CGFloat bodyX = x;
                CGFloat bodyY = (kBarHeight - bodyH) * 0.5;
                NSRect bodyRect = NSMakeRect(bodyX, bodyY, bodyW, bodyH);
                NSBezierPath *outer = [NSBezierPath bezierPathWithRoundedRect:bodyRect xRadius:3.2 yRadius:3.2];
                NSColor *borderCol = [fgColor colorWithAlphaComponent:0.58];
                NSColor *fillCol = power.healthHold ? [NSColor systemBlueColor]
                                 : (pwrCharging ? (chargeTier == PianoChargeTierPpsSuper ? [NSColor systemMintColor] : [NSColor systemGreenColor])
                                 : (soc <= 20 ? [NSColor systemRedColor] : fgColor));
                [[fgColor colorWithAlphaComponent:0.15] setFill];
                [outer fill];
                [borderCol setStroke];
                outer.lineWidth = 0.9;
                [outer stroke];

                NSRect nub = NSMakeRect(bodyX + bodyW + 0.8, (kBarHeight - 4.6) * 0.5, 1.5, 4.6);
                [borderCol setFill];
                [[NSBezierPath bezierPathWithRoundedRect:nub xRadius:0.75 yRadius:0.75] fill];

                NSRect innerRect = NSInsetRect(bodyRect, 1.1, 1.1);
                NSRect fillRect = NSMakeRect(innerRect.origin.x, innerRect.origin.y,
                                             innerRect.size.width * ((CGFloat)soc / 100.0), innerRect.size.height);
                CGContextSaveGState(cgCtx);
                [[NSBezierPath bezierPathWithRoundedRect:innerRect xRadius:2.1 yRadius:2.1] addClip];
                [fillCol setFill];
                NSRectFill(fillRect);
                CGContextRestoreGState(cgCtx);

                NSString *socText = [NSString stringWithFormat:@"%d", soc];
                NSFont *socFont = [NSFont systemFontOfSize:(soc == 100 ? 7.6 : 8.5) weight:NSFontWeightHeavy];
                NSDictionary<NSAttributedStringKey, id> *baseAttrs =
                    @{ NSFontAttributeName: socFont, NSForegroundColorAttributeName: fgColor };
                NSSize tsz = [socText sizeWithAttributes:baseAttrs];
                NSPoint tp = NSMakePoint(NSMidX(bodyRect) - tsz.width * 0.5,
                                         NSMidY(bodyRect) - tsz.height * 0.5);
                [socText drawAtPoint:tp withAttributes:baseAttrs];

                NSAppearanceName bestName = [[NSAppearance currentDrawingAppearance]
                    bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
                BOOL isDarkBar = [bestName isEqualToString:NSAppearanceNameDarkAqua];
                NSColor *fillTxtCol = (pwrCharging || power.healthHold || soc <= 20)
                    ? [NSColor whiteColor]
                    : (isDarkBar ? [NSColor blackColor] : [NSColor whiteColor]);
                NSDictionary<NSAttributedStringKey, id> *fillAttrs =
                    @{ NSFontAttributeName: socFont, NSForegroundColorAttributeName: fillTxtCol };
                CGContextSaveGState(cgCtx);
                CGContextClipToRect(cgCtx, NSRectToCGRect(fillRect));
                [socText drawAtPoint:tp withAttributes:fillAttrs];
                CGContextRestoreGState(cgCtx);

                if (pwrCharging && (pwrIcon || _boltFillIcon || _boltIcon)) {
                    CGFloat boltY = (kBarHeight - 10.0) * 0.5;
                    if (chargeTier == PianoChargeTierPpsSuper) {
                        NSImage *fastImg = _boltFillIcon ?: pwrIcon;
                        NSColor *superCol = [NSColor systemMintColor];
                        CGRect b1 = CGRectMake(bodyX + bodyW + 3.2, boltY, 6.2, 10.0);
                        CGRect b2 = CGRectMake(bodyX + bodyW + 8.4, boltY, 6.2, 10.0);
                        drawTintedIcon(cgCtx, fastImg, b1, superCol.CGColor);
                        drawTintedIcon(cgCtx, fastImg, b2, superCol.CGColor);
                    } else if (chargeTier == PianoChargeTierPdFast) {
                        NSImage *fastImg = _boltFillIcon ?: pwrIcon;
                        CGRect boltRect = CGRectMake(bodyX + bodyW + 3.5, boltY, 6.8, 10.0);
                        drawTintedIcon(cgCtx, fastImg, boltRect, [NSColor systemGreenColor].CGColor);
                    } else {
                        NSImage *slowImg = _boltIcon ?: pwrIcon;
                        CGRect boltRect = CGRectMake(bodyX + bodyW + 3.5, boltY, 6.8, 10.0);
                        drawTintedIcon(cgCtx, slowImg, boltRect, [NSColor systemYellowColor].CGColor);
                    }
                }

                CGFloat vx = x + pwrIconW + kIconTextGapX;
                NSSize vsz = [pwrStr sizeWithAttributes:drawAttrs];
                CGFloat rightEdge = MAX(vx + vsz.width, x + pwrSlotW);
                [pwrStr drawAtPoint:NSMakePoint(rightEdge - vsz.width, textY) withAttributes:drawAttrs];
            } else {
                drawIconText(x, pwrIcon, pwrIconW, kIconTextGapX, pwrStr, x + pwrSlotW);
            }
        }
    });
}

@end
