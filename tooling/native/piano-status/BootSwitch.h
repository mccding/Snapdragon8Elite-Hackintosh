// SPDX-License-Identifier: BSD-2-Clause-Patent
// OS switch support for PianoStatus (Xiaomi Pad 8 Pro / OpenArmBoot).
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

BOOL pianoHaveWindows(void);
BOOL pianoHaveAndroid(void);
NSString *_Nullable pianoPendingNext(void);
BOOL pianoPerformSwitch(NSString *target, BOOL restart, NSString *_Nullable *_Nullable errorOut);

NS_ASSUME_NONNULL_END
