// SPDX-License-Identifier: BSD-2-Clause-Patent
// Aqua session agent: enforces screen lock on sleep/wake (compensating for
// offline AppleKeyStore), reports lock-screen state changes to piano-fpd,
// and supervises the Lock-Screen Touch ID HUD child process without registering
// an extra LaunchAgent in macOS Background Task Management.
#include "piano_ipc.h"
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dlfcn.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>

extern char **environ;
typedef void (*SACLockScreenImmediateFn)(void);

#define HUD_APP_BIN "/Library/PreferencePanes/XiaomiFingerprint.prefPane/Contents/Helpers/XiaomiFingerprintHUD.app/Contents/MacOS/Xiaomi Fingerprint"

static io_connect_t g_root_port = IO_OBJECT_NULL;
static SACLockScreenImmediateFn g_sac_lock = NULL;
static int g_locked_before_sleep = 0;
static int g_sent_locked = -1;
static pid_t g_hud_pid = -1;

static void stop_hud(void) {
    if (g_hud_pid > 0) {
        kill(g_hud_pid, SIGTERM);
        int st = 0;
        (void)waitpid(g_hud_pid, &st, WNOHANG);
        g_hud_pid = -1;
    }
}

static void on_term(int sig) {
    (void)sig;
    stop_hud();
    _exit(0);
}

static void ensure_hud_running(void) {
    if (g_hud_pid > 0) {
        int st = 0;
        pid_t r = waitpid(g_hud_pid, &st, WNOHANG);
        if (r == 0) return;
        g_hud_pid = -1;
    }
    if (access(HUD_APP_BIN, X_OK) != 0) return;
    char *argv[] = { (char *)HUD_APP_BIN, (char *)"--lock-hud", NULL };
    pid_t pid = -1;
    if (posix_spawn(&pid, HUD_APP_BIN, NULL, NULL, argv, environ) == 0 && pid > 0) {
        g_hud_pid = pid;
    }
}

static void load_sac_lock(void) {
    static const char *paths[] = {
        "/System/Library/PrivateFrameworks/login.framework/Versions/A/login",
        "/System/Library/PrivateFrameworks/login.framework/login",
        NULL
    };
    for (int i = 0; paths[i]; ++i) {
        void *handle = dlopen(paths[i], RTLD_LAZY | RTLD_LOCAL);
        if (!handle) continue;
        void *sym = dlsym(handle, "SACLockScreenImmediate");
        if (sym) {
            g_sac_lock = (SACLockScreenImmediateFn)sym;
            return;
        }
    }
    syslog(LOG_ERR, "piano-lock-agent: SACLockScreenImmediate not found");
}

static int session_flag(CFDictionaryRef state, CFStringRef key) {
    CFTypeRef value = CFDictionaryGetValue(state, key);
    if (!value) return -1;
    if (CFGetTypeID(value) == CFBooleanGetTypeID()) return CFBooleanGetValue(value) ? 1 : 0;
    int number = 0;
    if (CFGetTypeID(value) == CFNumberGetTypeID() && CFNumberGetValue(value, kCFNumberIntType, &number))
        return number != 0 ? 1 : 0;
    return -1;
}

static int session_state(int *on_console, int *screen_locked) {
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    if (!session) return 0;
    int c = session_flag(session, kCGSessionOnConsoleKey);
    int l = session_flag(session, CFSTR("CGSSessionScreenIsLocked"));
    CFRelease(session);
    if (on_console) *on_console = (c == 1);
    if (screen_locked) *screen_locked = (l == 1);
    return 1;
}

static int should_lock_on_sleep(void) {
    CFPropertyListRef val = CFPreferencesCopyAppValue(CFSTR("askForPassword"), CFSTR("com.apple.screensaver"));
    if (!val) return 1;
    int enabled = 1;
    if (CFGetTypeID(val) == CFBooleanGetTypeID()) {
        enabled = CFBooleanGetValue((CFBooleanRef)val) ? 1 : 0;
    } else if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        int n = 1;
        if (CFNumberGetValue((CFNumberRef)val, kCFNumberIntType, &n)) enabled = (n != 0);
    }
    CFRelease(val);
    return enabled;
}

static void notify_daemon(int locked, int force) {
    if (!force && locked == g_sent_locked) return;
    FpRequest request = {.version = FP_VERSION, .action = FP_LOCK_EVENT, .value = (uint32_t)(locked ? 1 : 0)};
    FpReply reply;
    FpCode result = fp_exchange(&request, NULL, NULL, &reply);
    if (result == FP_SUCCESS || result == FP_DENIED) g_sent_locked = locked ? 1 : 0;
}

static void lock_screen_now(int wait_for_lock) {
    if (!g_sac_lock) return;
    g_sac_lock();
    if (!wait_for_lock) return;
    for (int i = 0; i < 25; ++i) {
        int on_console = 0, locked = 0;
        if (session_state(&on_console, &locked) && locked) break;
        usleep(20000);
    }
}

static void sample(CFRunLoopTimerRef timer, void *unused) {
    (void)timer;
    (void)unused;
    static unsigned ticks = 0;
    if ((ticks++ % 4) == 0) ensure_hud_running();
    int on_console = 0, locked = 0;
    if (!session_state(&on_console, &locked)) return;
    if (!on_console) { g_sent_locked = -1; return; }
    notify_daemon(locked, 0);
}

static void screen_note(CFNotificationCenterRef center, void *observer, CFNotificationName name,
                        const void *object, CFDictionaryRef userInfo) {
    (void)center; (void)observer; (void)object; (void)userInfo;
    int on_console = 0, locked = 0;
    if (!session_state(&on_console, &locked) || !on_console) return;
    if (CFEqual(name, CFSTR("com.apple.screenIsLocked"))) notify_daemon(1, 1);
    else if (CFEqual(name, CFSTR("com.apple.screenIsUnlocked"))) notify_daemon(0, 1);
}

static void wake_check_timer(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    (void)info;
    int on_console = 0, locked = 0;
    if (!session_state(&on_console, &locked) || !on_console) return;
    if (g_locked_before_sleep) {
        g_locked_before_sleep = 0;
        if (!locked && should_lock_on_sleep()) {
            syslog(LOG_NOTICE, "piano-lock-agent: re-enforcing screen lock after wake");
            lock_screen_now(1);
            (void)session_state(&on_console, &locked);
        }
    }
    notify_daemon(locked, 1);
}

static void power_callback(void *refcon, io_service_t service, natural_t msg_type, void *msg_arg) {
    (void)refcon;
    (void)service;
    switch (msg_type) {
    case kIOMessageCanSystemSleep:
        IOAllowPowerChange(g_root_port, (long)msg_arg);
        break;
    case kIOMessageSystemWillSleep: {
        int on_console = 0, locked = 0;
        if (session_state(&on_console, &locked) && on_console && should_lock_on_sleep()) {
            g_locked_before_sleep = 1;
            if (!locked) {
                syslog(LOG_NOTICE, "piano-lock-agent: locking screen before sleep");
                lock_screen_now(1);
            }
            notify_daemon(1, 1);
        } else {
            g_locked_before_sleep = 0;
        }
        IOAllowPowerChange(g_root_port, (long)msg_arg);
        break;
    }
    case kIOMessageSystemHasPoweredOn: {
        int on_console = 0, locked = 0;
        if (session_state(&on_console, &locked) && on_console && (locked || g_locked_before_sleep)) {
            notify_daemon(1, 1);
        }
        CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
            kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 0.15, 0, 0, 0, wake_check_timer, NULL);
        if (timer) {
            CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopCommonModes);
            CFRelease(timer);
        }
        break;
    }
    default:
        break;
    }
}

int main(void) {
    if (getuid() < 500 || getuid() != geteuid()) return 1;
    openlog("piano-lock-agent", LOG_PID, LOG_AUTH);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    load_sac_lock();
    ensure_hud_running();

    IONotificationPortRef notify_port = NULL;
    io_object_t notifier = IO_OBJECT_NULL;
    g_root_port = IORegisterForSystemPower(NULL, &notify_port, power_callback, &notifier);
    if (g_root_port != IO_OBJECT_NULL && notify_port) {
        CFRunLoopAddSource(CFRunLoopGetCurrent(),
                           IONotificationPortGetRunLoopSource(notify_port),
                           kCFRunLoopCommonModes);
    }

    CFNotificationCenterRef dist = CFNotificationCenterGetDistributedCenter();
    if (dist) {
        CFNotificationCenterAddObserver(dist, NULL, screen_note, CFSTR("com.apple.screenIsLocked"),
                                        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
        CFNotificationCenterAddObserver(dist, NULL, screen_note, CFSTR("com.apple.screenIsUnlocked"),
                                        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
    }

    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent(), 0.5, 0, 0, sample, NULL);
    if (!timer) return 1;
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopCommonModes);
    CFRelease(timer);
    CFRunLoopRun();
    stop_hud();
    return 0;
}
