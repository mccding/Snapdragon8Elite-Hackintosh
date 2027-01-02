// SPDX-License-Identifier: BSD-2-Clause-Patent
// OS switch support for PianoStatus (Xiaomi Pad 8 Pro / OpenArmBoot).
// Uses the pre-authorized sudo helper /usr/local/libexec/piano-switch-exec
// (windows|android) and inspects /Volumes/PIANOESP/OpenArmBoot-next.txt when mounted.
#import "BootSwitch.h"
#include <unistd.h>

static NSString *const kSwitchHelperPath = @"/usr/local/libexec/piano-switch-exec";
static NSString *const kPendingFilePath  = @"/Volumes/PIANOESP/OpenArmBoot-next.txt";

static BOOL helperAvailable(void) {
    return access(kSwitchHelperPath.fileSystemRepresentation, X_OK) == 0;
}

BOOL pianoHaveWindows(void) {
    return helperAvailable();
}

BOOL pianoHaveAndroid(void) {
    return helperAvailable();
}

NSString *pianoPendingNext(void) {
    NSString *raw = [NSString stringWithContentsOfFile:kPendingFilePath
                                              encoding:NSUTF8StringEncoding
                                                 error:nil];
    if (!raw) return nil;
    NSString *trimmed = [[raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] lowercaseString];
    if (trimmed.length == 0 || [trimmed isEqualToString:@"macos"]) {
        return nil;
    }
    return trimmed;
}

BOOL pianoPerformSwitch(NSString *target, BOOL restart, NSString **errorOut) {
    NSString *lower = [target lowercaseString];
    if ([lower isEqualToString:@"none"]) {
        NSError *rmErr = nil;
        if ([[NSFileManager defaultManager] fileExistsAtPath:kPendingFilePath]) {
            if (![[NSFileManager defaultManager] removeItemAtPath:kPendingFilePath error:&rmErr]) {
                if (errorOut) *errorOut = rmErr.localizedDescription ?: @"Failed to clear pending boot target";
                return NO;
            }
        }
        return YES;
    }

    if (![lower isEqualToString:@"windows"] && ![lower isEqualToString:@"android"]) {
        if (errorOut) *errorOut = [NSString stringWithFormat:@"Unknown boot target '%@'", target];
        return NO;
    }
    if (!helperAvailable()) {
        if (errorOut) *errorOut = @"缺少 /usr/local/libexec/piano-switch-exec";
        return NO;
    }

    if (!restart) {
        NSError *wErr = nil;
        if (![lower writeToFile:kPendingFilePath atomically:YES encoding:NSUTF8StringEncoding error:&wErr]) {
            if (errorOut) *errorOut = wErr.localizedDescription ?: @"Failed to write OpenArmBoot-next.txt";
            return NO;
        }
        return YES;
    }

    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/sudo"];
    task.arguments = @[ @"-n", kSwitchHelperPath, lower ];
    NSPipe *errPipe = [NSPipe pipe];
    task.standardError = errPipe;
    task.standardOutput = [NSPipe pipe];

    NSError *launchErr = nil;
    if (![task launchAndReturnError:&launchErr]) {
        if (errorOut) *errorOut = launchErr.localizedDescription ?: @"无法启动切系统助手";
        return NO;
    }
    [task waitUntilExit];
    if (task.terminationStatus != 0) {
        NSData *errData = [[errPipe fileHandleForReading] readDataToEndOfFile];
        NSString *errMsg = [[NSString alloc] initWithData:errData encoding:NSUTF8StringEncoding];
        errMsg = [errMsg stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (errorOut) {
            *errorOut = errMsg.length > 0
                ? errMsg
                : [NSString stringWithFormat:@"piano-switch-exec 退出码 %d", task.terminationStatus];
        }
        return NO;
    }
    return YES;
}
