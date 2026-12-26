// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "piano_fp_client.h"
#include "piano_fp_db.h"
#include <IOKit/IOMessage.h>
#if __has_include(<IOKit/hid/IOHIDUserDevice.h>)
#include <IOKit/hid/IOHIDUserDevice.h>
#else
#include <IOKit/hidsystem/IOHIDUserDevice.h>
#endif
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <launch.h>
#include <mach/mach_time.h>
#include <membership.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>

#define DB_PATH PIANO_FP_STORAGE_BASE "metadata.v1"
#define OWNER_PATH PIANO_FP_STORAGE_BASE "owner"
#define PAM_PATH "/etc/pam.d/sudo_local"
#define LOCK_PAM_PATH "/etc/pam.d/screensaver"
#define LOCK_HUD_PATH "/var/run/piano-fp-lock.json"
#define PAM_LINE "auth sufficient " PIANO_FP_STORAGE_BASE "bin/pam_piano_fp.so\n"
enum { MAX_CLIENTS = 12, IDLE_MS = 60000, WAKE_RETRY_MS = 1000, WAKE_WINDOW_MS = 15000,
       CLIENT_WAIT_MS = 2500, LOCK_RECEIPT_MS = 4000 };

static PianoFpClient client;
static GfEngine engine;
static uid_t owner;
static uuid_t owner_uuid;
static pthread_mutex_t hardware = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t operation = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t receipt_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t lock_watch_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t lock_watch_cond = PTHREAD_COND_INITIALIZER;
static atomic_bool sleeping;
static atomic_bool screen_locked;
static atomic_bool client_waiting;
static atomic_uint power_epoch;
static atomic_uint lock_epoch;
static atomic_uint clients;
static unsigned hardware_waiters; // Protected by operation.
static io_connect_t power_port;
static uint64_t last_used, recovery_until, retry_at;
static unsigned seen_epoch, recovery_epoch, refreshed_lock_epoch;

typedef struct {
    bool valid;
    uid_t uid;
    unsigned power_epoch, lock_epoch;
    uint64_t expires_ms;
} LockReceipt;
static LockReceipt receipt;

typedef struct { unsigned power_epoch, lock_epoch; } LockWatch;

typedef struct {
    int fd;
    uid_t peer, actor;
    unsigned epoch, lock_epoch;
    atomic_bool cancelled;
} Task;
static Task *active;

static uint64_t now_ms(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000;
}
static bool same_owner(void) {
    uuid_t current;
    return !mbr_uid_to_uuid(owner, current) && !uuid_compare(owner_uuid, current);
}
static bool dir_safe(const char *path) {
    struct stat st;
    return !lstat(path, &st) && S_ISDIR(st.st_mode) && !st.st_uid && !(st.st_mode & 0022);
}
static bool storage_tree_safe(void) {
    return dir_safe("/private/var/piano") &&
           dir_safe("/private/var/piano/fingerprint") &&
           dir_safe("/private/var/piano/fingerprint/bin");
}
static void wake_lock_watch(void) {
    pthread_mutex_lock(&lock_watch_mutex);
    pthread_cond_broadcast(&lock_watch_cond);
    pthread_mutex_unlock(&lock_watch_mutex);
}
static bool read_owner(void) {
    int fd = open(OWNER_PATH, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    char text[80] = {0}, uuid_text[37] = {0}, extra;
    struct stat st;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_uid &&
              st.st_nlink == 1 && (st.st_mode & 0777) == 0600 &&
              st.st_size > 0 && st.st_size < (off_t)sizeof(text) &&
              read(fd, text, (size_t)st.st_size) == st.st_size;
    close(fd);
    unsigned configured;
    if (!ok || sscanf(text, "%u %36s %c", &configured, uuid_text, &extra) != 2 ||
        configured < 500 || configured == UINT32_MAX || uuid_parse(uuid_text, owner_uuid)) return false;
    owner = configured;
    return same_owner();
}
static bool console_owner(void) {
    uid_t uid = (uid_t)-1;
    CFStringRef name = SCDynamicStoreCopyConsoleUser(NULL, &uid, NULL);
    if (!name) return false;
    CFRelease(name);
    return uid == owner;
}
static bool pam_entry_installed(const char *path) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    bool safe = !fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_uid &&
                st.st_nlink == 1 && !(st.st_mode & 022) && st.st_size <= 16384;
    FILE *file = safe ? fdopen(fd, "r") : NULL;
    if (!file) {
        close(fd);
        return false;
    }
    char line[256];
    bool found = false;
    while (fgets(line, sizeof(line), file)) {
        if (!strcmp(line, PAM_LINE)) { found = true; break; }
        if (!strchr(line, '\n')) {
            int c;
            do { c = fgetc(file); } while (c != '\n' && c != EOF);
        }
    }
    fclose(file);
    return found;
}
static bool pam_installed(void) {
    return pam_entry_installed(PAM_PATH);
}
static bool lock_pam_installed(void) {
    return pam_entry_installed(LOCK_PAM_PATH);
}
static uint64_t new_challenge(void) {
    uint64_t challenge;
    do { arc4random_buf(&challenge, sizeof(challenge)); } while (!challenge);
    return challenge;
}
static void invalidate_receipt(void) {
    pthread_mutex_lock(&receipt_mutex);
    receipt.valid = false;
    pthread_mutex_unlock(&receipt_mutex);
}
static void publish_lock_hud(const char *phase);
// Caller holds receipt_mutex.
static bool receipt_current(void) {
    return receipt.valid && receipt.uid == owner && !atomic_load(&sleeping) &&
           atomic_load(&screen_locked) && receipt.power_epoch == atomic_load(&power_epoch) &&
           receipt.lock_epoch == atomic_load(&lock_epoch) && now_ms() <= receipt.expires_ms;
}
static bool emit(Task *task, FpReply reply) {
    reply.version = FP_VERSION;
    return fp_write_packet(task->fd, &reply, sizeof(reply), 750);
}
static bool keep_going(void *opaque) {
    Task *task = opaque;
    return !atomic_load(&sleeping) && task->epoch == atomic_load(&power_epoch) &&
           !atomic_load(&task->cancelled) && !fp_disconnected(task->fd);
}
static bool keep_going_lock(void *opaque) {
    Task *task = opaque;
    return keep_going(task) && task->lock_epoch == atomic_load(&lock_epoch);
}
static bool keep_watching_lock(void *opaque) {
    const LockWatch *watch = opaque;
    return !atomic_load(&sleeping) && watch->power_epoch == atomic_load(&power_epoch) &&
           atomic_load(&screen_locked) && watch->lock_epoch == atomic_load(&lock_epoch) &&
           !atomic_load(&client_waiting);
}
static void progress(void *opaque, GfEvent event) {
    Task *task = opaque;
    if (event.kind != GF_EVENT_PROGRESS && event.kind != GF_EVENT_RETRY && event.kind != GF_EVENT_ENROLLED)
        return;
    FpReply reply = {.frame = FP_PROGRESS, .value = event.remaining};
    if (event.kind == GF_EVENT_RETRY)
        snprintf(reply.message, sizeof(reply.message), "Try a different area of your finger (Goodix %u).", event.error);
    else if (event.kind == GF_EVENT_ENROLLED)
        strlcpy(reply.message, "Saving fingerprint…", sizeof(reply.message));
    else
        snprintf(reply.message, sizeof(reply.message), "Lift your finger. %u samples remaining.", event.remaining);
    if (!emit(task, reply)) atomic_store(&task->cancelled, true);
}
static bool awake(void *unused) {
    (void)unused;
    return !atomic_load(&sleeping);
}
static GfResult prepare_sensor(GfContinue go, void *context) {
    if (!go(context)) return GF_CANCELLED;
    unsigned epoch = atomic_load(&power_epoch);
    if (seen_epoch != epoch) {
        engine.ready = false;
        seen_epoch = epoch;
    }
    kern_return_t r = piano_fp_open(&client);
    if (r != KERN_SUCCESS) {
        engine.last_io = r;
        return GF_IO;
    }
    GfResult result = gf_init(&engine, go, context);
    if (result == GF_IO && !engine.ready &&
        (engine.last_io == kIOReturnOffline || engine.last_io == MACH_SEND_INVALID_DEST ||
         engine.last_io == kIOReturnNoDevice))
        piano_fp_close(&client);
    return result;
}
static GfResult make_ready(Task *task) {
    return prepare_sensor(task ? keep_going : awake, task);
}
static FpCode report_gf(GfResult r, FpReply *reply) {
    switch (r) {
        case GF_OK: return FP_SUCCESS;
        case GF_TIMEOUT: return FP_TIMEOUT;
        case GF_CANCELLED: return FP_CANCELLED;
        case GF_NO_MATCH: return FP_NO_MATCH;
        case GF_FULL: return FP_FULL;
        case GF_STALE:
        case GF_IO:
        case GF_PROTOCOL:
        case GF_DEVICE:
            snprintf(reply->message, sizeof(reply->message),
                     "Sensor error %u (command %u, IOKit 0x%08x, SCM %d, QTEE %d, refusal %d, Goodix %u).",
                     r, engine.last_command, (uint32_t)engine.last_io, engine.last_scm,
                     engine.last_qtee, engine.last_refusal, engine.last_goodix);
            return FP_UNAVAILABLE;
    }
    return FP_FAILED;
}
static FpCode metadata_error(FpReply *reply) {
    strlcpy(reply->message, "Could not read or commit fingerprint metadata.", sizeof(reply->message));
    return FP_FAILED;
}
static FpCode set_policy(const FpRequest *req, FpDb *db, FpReply *reply) {
    uint32_t flag = req->action == FP_SUDO_SET ? FP_SUDO_ENABLED : FP_LOCK_REQUESTED;
    if (req->value && flag == FP_SUDO_ENABLED && (!db->count || !pam_installed())) {
        strlcpy(reply->message, "Enroll a finger and install the opt-in sudo_local entry first.", sizeof(reply->message));
        return FP_UNAVAILABLE;
    }
    bool lock_installed = (reply->flags & FP_LOCK_READY) != 0;
    if (req->value && flag == FP_LOCK_REQUESTED && lock_installed && !db->count) {
        strlcpy(reply->message, "Enroll a finger before enabling lock-screen unlock.", sizeof(reply->message));
        return FP_UNAVAILABLE;
    }
    FpDb updated = *db;
    if (req->value) updated.flags |= flag;
    else updated.flags &= ~flag;
    if (!fp_db_write(DB_PATH, &updated)) return metadata_error(reply);
    *db = updated;
    if (flag == FP_LOCK_REQUESTED && !req->value) {
        invalidate_receipt();
        publish_lock_hud("disabled");
    } else if (flag == FP_LOCK_REQUESTED && req->value && lock_installed && db->count) {
        publish_lock_hud(atomic_load(&screen_locked) ? "ready" : "idle");
    }
    if (req->value && flag == FP_LOCK_REQUESTED && !lock_installed)
        strlcpy(reply->message, "Preference saved. Install the optional lock-screen PAM entries to activate it.", sizeof(reply->message));
    return FP_SUCCESS;
}
static FpCode enumerate(FpDb *db, FpReply *reply, size_t *count) {
    GfFinger ids[GF_MAX_FINGERS];
    GfResult r = gf_list(&engine, ids, count);
    if (r != GF_OK) return report_gf(r, reply);
    if (fp_db_reconcile(db, ids, *count)) {
        invalidate_receipt();
        if (!fp_db_write(DB_PATH, db)) return metadata_error(reply);
    }
    return FP_SUCCESS;
}
static FpCode verify(Task *task, FpDb *db, bool sudo_auth, FpReply *reply) {
    if (!db->count || !console_owner() || atomic_load(&screen_locked) ||
        (sudo_auth && (!(db->flags & FP_SUDO_ENABLED) || !pam_installed()))) return FP_DENIED;
    uint64_t challenge = sudo_auth ? new_challenge() : 0;
    if (!emit(task, (FpReply){.frame = FP_PROMPT, .message = "Touch the fingerprint sensor."}))
        return FP_CANCELLED;
    GfFinger matched;
    GfResult r = gf_verify(&engine, sudo_auth ? 8000 : 25000, challenge, keep_going,
                           sudo_auth ? NULL : progress, task, &matched);
    if (r != GF_OK) return report_gf(r, reply);
    if (!keep_going(task) || !same_owner() || !console_owner() || atomic_load(&screen_locked))
        return FP_CANCELLED;
    FpRecord *finger = fp_db_find(db, matched);
    if (!finger) return FP_NO_MATCH;
    if (!sudo_auth) {
        reply->gid = matched.gid;
        reply->fid = matched.fid;
        memcpy(reply->name, finger->name, sizeof(reply->name));
    }
    return FP_SUCCESS;
}
static FpCode verify_lock(Task *task, const FpRequest *req, FpDb *db, FpReply *reply) {
    if (!(reply->flags & FP_LOCK_READY) || !(db->flags & FP_LOCK_REQUESTED) ||
        !db->count || !console_owner()) return FP_DENIED;
    if (!keep_going_lock(task)) return FP_CANCELLED;
    pthread_mutex_lock(&receipt_mutex);
    bool accepted = keep_going_lock(task) && receipt_current();
    if (accepted) receipt.valid = false;
    pthread_mutex_unlock(&receipt_mutex);
    if (accepted) {
        syslog(LOG_NOTICE, "piano-fpd: lock-screen PAM consumed hardware-verified receipt");
        return FP_SUCCESS;
    }
    if (req->value == 1) return FP_DENIED;

    GfResult r = prepare_sensor(keep_going_lock, task);
    if (r != GF_OK) return report_gf(r, reply);
    GfFinger matched;
    r = gf_verify(&engine, 10000, new_challenge(), keep_going_lock, NULL, task, &matched);
    if (r != GF_OK) return report_gf(r, reply);
    if (!keep_going_lock(task) || !same_owner() || !console_owner()) return FP_CANCELLED;
    return fp_db_find(db, matched) ? FP_SUCCESS : FP_NO_MATCH;
}
static FpCode enroll(Task *task, const FpRequest *req, FpDb *db, FpReply *reply) {
    if (db->count >= GF_MAX_FINGERS) return FP_FULL;
    if (!console_owner()) return FP_DENIED;
    if (!emit(task, (FpReply){.frame = FP_PROMPT, .message = "Touch and lift your finger repeatedly."}))
        return FP_CANCELLED;
    GfFinger id;
    GfResult r = gf_enroll(&engine, 180000, keep_going, progress, task, &id);
    if (r != GF_OK) return report_gf(r, reply);
    GfFinger stored[GF_MAX_FINGERS];
    size_t count = 0;
    r = gf_list(&engine, stored, &count);
    bool present = false;
    for (size_t i = 0; r == GF_OK && i < count; ++i)
        if (stored[i].gid == id.gid && stored[i].fid == id.fid) present = true;
    if (r != GF_OK || !present) {
        FpCode code = report_gf(r == GF_OK ? GF_PROTOCOL : r, reply);
        if (gf_delete(&engine, id) != GF_OK) syslog(LOG_WARNING, "Could not roll back unconfirmed enrollment");
        return code;
    }
    FpRecord *record = &db->records[db->count++];
    record->uid = owner;
    record->id = id;
    if (req->name[0]) memcpy(record->name, req->name, sizeof(record->name));
    else snprintf(record->name, sizeof(record->name), "Fingerprint %u", id.fid);
    bool authorized = keep_going(task) && same_owner() && console_owner();
    if (!authorized || !fp_db_write(DB_PATH, db)) {
        if (gf_delete(&engine, id) != GF_OK) syslog(LOG_WARNING, "Could not roll back unowned GID %u FID %u", id.gid, id.fid);
        return authorized ? metadata_error(reply) : FP_CANCELLED;
    }
    reply->gid = id.gid;
    reply->fid = id.fid;
    memcpy(reply->name, record->name, sizeof(reply->name));
    return FP_SUCCESS;
}
static FpCode remove_owned(Task *task, FpDb *db, const FpRequest *req, FpReply *reply) {
    for (size_t i = db->count; i > 0; --i) {
        GfFinger id = db->records[i - 1].id;
        if (req->action == FP_DELETE && id.fid != req->fid) continue;
        if (!keep_going(task)) return FP_CANCELLED;
        GfResult r = gf_delete(&engine, id);
        if (r != GF_OK) return report_gf(r, reply);
        invalidate_receipt();
        GfFinger remaining[GF_MAX_FINGERS];
        size_t count;
        r = gf_list(&engine, remaining, &count);
        if (r != GF_OK) return report_gf(r, reply);
        for (size_t n = 0; n < count; ++n)
            if (remaining[n].gid == id.gid && remaining[n].fid == id.fid) return report_gf(GF_PROTOCOL, reply);
        fp_db_remove(db, i - 1);
        if (!fp_db_write(DB_PATH, db)) return metadata_error(reply);
        if (req->action == FP_DELETE) return FP_SUCCESS;
    }
    return req->action == FP_DELETE ? FP_NOT_FOUND : FP_SUCCESS;
}
static FpCode status(FpReply *reply) {
    PianoFpInfo info;
    kern_return_t open = piano_fp_open(&client);
    if (open != KERN_SUCCESS) {
        engine.last_io = open;
        return report_gf(GF_IO, reply);
    }
    GfResult r = gf_info(&engine, &info);
    if (r != GF_OK) return report_gf(r, reply);
    snprintf(reply->message, sizeof(reply->message),
             "ABI %u state 0x%x generation %u controller 0x%x chip 0x%02x GPIO85 level %u edges %u SCM %d QTEE %d fs %u",
             info.abiVersion, info.state, info.generation, info.controller, engine.chip, info.irqLevel,
             info.irqCount, info.lastScm, info.lastQtee, info.lastStorageError);
    return FP_SUCCESS;
}

static FpCode perform(Task *task, const FpRequest *req, FpReply *reply) {
    if (req->action == FP_PING) return FP_SUCCESS;
    if (req->action == FP_STATUS) return status(reply);
    FpDb db;
    if (!fp_db_read(DB_PATH, owner, &db)) return metadata_error(reply);
    reply->flags |= db.flags;
    if (req->action == FP_SUDO_CHECK)
        return (db.flags & FP_SUDO_ENABLED) && db.count && pam_installed() ? FP_SUCCESS : FP_DENIED;
    if (req->action == FP_SUDO_SET || req->action == FP_LOCK_SET) {
        FpCode code = set_policy(req, &db, reply);
        reply->flags = db.flags | (reply->flags & (FP_PAM_INSTALLED | FP_LOCK_READY));
        return code;
    }
    if (req->action == FP_LOCK_VERIFY) return verify_lock(task, req, &db, reply);
    if (req->action == FP_SUDO_VERIFY && (!(db.flags & FP_SUDO_ENABLED) || !db.count ||
                                          !pam_installed())) return FP_DENIED;
    GfResult r = make_ready(task);
    if (r != GF_OK) return report_gf(r, reply);
    if (req->action == FP_INIT) return status(reply);
    if (req->action == FP_PROBE_IRQ) {
        PianoFpIrqStatus irq;
        r = gf_probe_irq(&engine, 1000, &irq);
        if (r == GF_OK) snprintf(reply->message, sizeof(reply->message), "GPIO85 level %u count %u flags 0x%x generation %u",
                                 irq.level, irq.count, irq.flags, irq.generation);
        return report_gf(r, reply);
    }
    size_t actual;
    FpCode code = enumerate(&db, reply, &actual);
    if (code != FP_SUCCESS) return code;
    reply->flags = db.flags | (reply->flags & (FP_PAM_INSTALLED | FP_LOCK_READY));
    switch (req->action) {
        case FP_LIST:
            for (size_t i = 0; i < db.count; ++i) {
                const FpRecord *record = &db.records[i];
                FpReply frame = {.frame = FP_FINGER, .gid = record->id.gid, .fid = record->id.fid};
                memcpy(frame.name, record->name, sizeof(frame.name));
                if (!emit(task, frame)) return FP_CANCELLED;
            }
            reply->value = (uint32_t)(actual - db.count);
            return FP_SUCCESS;
        case FP_VERIFY: return verify(task, &db, false, reply);
        case FP_SUDO_VERIFY: return verify(task, &db, true, reply);
        case FP_ENROLL: return enroll(task, req, &db, reply);
        case FP_DELETE:
        case FP_DELETE_ALL: {
            FpCode result = remove_owned(task, &db, req, reply);
            reply->flags = db.flags | (reply->flags & (FP_PAM_INSTALLED | FP_LOCK_READY));
            return result;
        }
        case FP_RENAME: {
            FpRecord *record = fp_db_find(&db, (GfFinger){GF_GROUP, req->fid});
            if (!record) return FP_NOT_FOUND;
            memcpy(record->name, req->name, sizeof(record->name));
            return fp_db_write(DB_PATH, &db) ? FP_SUCCESS : metadata_error(reply);
        }
        default: return FP_INVALID;
    }
}
static IOHIDUserDeviceRef g_hid_kbd = NULL;
static dispatch_queue_t g_hid_queue = NULL;
static bool g_hid_kbd_failed = false;

static void ensure_hid_kbd(void) {
    if (g_hid_kbd || g_hid_kbd_failed) return;
    static const uint8_t desc[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
        0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
        0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xc0
    };
    CFDataRef reportDesc = CFDataCreate(kCFAllocatorDefault, desc, (CFIndex)sizeof(desc));
    if (reportDesc) {
        const void *keys[] = { CFSTR("ReportDescriptor"), CFSTR("Product"), CFSTR("VendorID"), CFSTR("ProductID"),
                               CFSTR("PrimaryUsagePage"), CFSTR("PrimaryUsage") };
        int32_t vid = 0x2717, pid = 0x8750, upage = 1, usage = 6;
        CFNumberRef vidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &vid);
        CFNumberRef pidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pid);
        CFNumberRef upNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &upage);
        CFNumberRef uNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &usage);
        const void *vals[] = { reportDesc, CFSTR("Piano Fingerprint Trigger"), vidNum, pidNum, upNum, uNum };
        CFDictionaryRef props = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 6,
                                                   &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (props) {
            g_hid_kbd = IOHIDUserDeviceCreateWithProperties(kCFAllocatorDefault, props, 0);
            CFRelease(props);
        }
        if (vidNum) CFRelease(vidNum);
        if (pidNum) CFRelease(pidNum);
        if (upNum) CFRelease(upNum);
        if (uNum) CFRelease(uNum);
        CFRelease(reportDesc);
    }
    if (!g_hid_kbd) {
        g_hid_kbd_failed = true;
        syslog(LOG_WARNING, "piano-fpd: virtual HID trigger unavailable; press Return on lock screen after touch");
        return;
    }
    g_hid_queue = dispatch_queue_create("org.unixnu.piano-fingerprint.hid", DISPATCH_QUEUE_SERIAL);
    if (g_hid_queue) {
        IOHIDUserDeviceSetDispatchQueue(g_hid_kbd, g_hid_queue);
        IOHIDUserDeviceActivate(g_hid_kbd);
    }
    syslog(LOG_NOTICE, "piano-fpd: virtual HID trigger ready");
    usleep(150000);
}

static void tap_return_key(void) {
    ensure_hid_kbd();
    if (!g_hid_kbd) return;
    // Submit a single space + Return ONLY after TrustZone hardware fingerprint match,
    // because macOS LWScreenLock ignores Return on an empty password field.
    // pam_piano_fp.so treats a lone space strictly as a receipt-only check (value=1).
    uint8_t sp_down[8] = {0, 0, 0x2c, 0, 0, 0, 0, 0};
    uint8_t ret_down[8] = {0, 0, 0x28, 0, 0, 0, 0, 0};
    uint8_t up[8] = {0};
    IOReturn r0 = IOHIDUserDeviceHandleReportWithTimeStamp(g_hid_kbd, mach_absolute_time(), sp_down, sizeof(sp_down));
    usleep(25000);
    IOHIDUserDeviceHandleReportWithTimeStamp(g_hid_kbd, mach_absolute_time(), up, sizeof(up));
    usleep(35000);
    IOReturn r1 = IOHIDUserDeviceHandleReportWithTimeStamp(g_hid_kbd, mach_absolute_time(), ret_down, sizeof(ret_down));
    usleep(25000);
    IOReturn r2 = IOHIDUserDeviceHandleReportWithTimeStamp(g_hid_kbd, mach_absolute_time(), up, sizeof(up));
    syslog(LOG_NOTICE, "piano-fpd: virtual unlock submit sent (r0=0x%x r1=0x%x r2=0x%x)", r0, r1, r2);
}

static bool acquire_hardware_for_client(void) {
    pthread_mutex_lock(&operation);
    ++hardware_waiters;
    atomic_store(&client_waiting, true);
    pthread_mutex_unlock(&operation);

    uint64_t deadline = now_ms() + CLIENT_WAIT_MS;
    bool locked = false;
    for (;;) {
        if (!pthread_mutex_trylock(&hardware)) { locked = true; break; }
        if (now_ms() >= deadline) break;
        usleep(10000);
    }

    pthread_mutex_lock(&operation);
    if (hardware_waiters > 0) --hardware_waiters;
    atomic_store(&client_waiting, hardware_waiters > 0);
    pthread_mutex_unlock(&operation);
    if (hardware_waiters == 0) wake_lock_watch();
    return locked;
}

static atomic_uint hud_seq;

static void publish_lock_hud(const char *phase) {
    static const char *last_phase = NULL;
    if (last_phase && !strcmp(last_phase, phase) &&
        (!strcmp(phase, "idle") || !strcmp(phase, "ready"))) return;
    last_phase = phase;
    unsigned seq = atomic_fetch_add(&hud_seq, 1) + 1;
    uint64_t ms = now_ms();
    char buf[192];
    int len = snprintf(buf, sizeof(buf),
                       "{\"phase\":\"%s\",\"seq\":%u,\"owner\":%u,\"ms\":%llu}\n",
                       phase, seq, (unsigned)owner, (unsigned long long)ms);
    if (len <= 0 || (size_t)len >= sizeof(buf)) return;
    const char *tmp = LOCK_HUD_PATH ".tmp";
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return;
    ssize_t w = write(fd, buf, (size_t)len);
    (void)fchmod(fd, 0644);
    close(fd);
    if (w == len) (void)rename(tmp, LOCK_HUD_PATH);
    else (void)unlink(tmp);
}

static void lock_watch_progress(void *opaque, GfEvent event) {
    (void)opaque;
    if (event.kind == GF_EVENT_DOWN) publish_lock_hud("scanning");
    else if (event.kind == GF_EVENT_RETRY) publish_lock_hud("retry");
    else if (event.kind == GF_EVENT_NO_MATCH) publish_lock_hud("no_match");
    else if (event.kind == GF_EVENT_MATCH) publish_lock_hud("matched");
}

static void *lock_watch_thread(void *unused) {
    (void)unused;
    bool was_watching = false;
    for (;;) {
        if (!atomic_load(&screen_locked) || atomic_load(&sleeping) ||
            atomic_load(&client_waiting) || !lock_pam_installed()) {
            if (was_watching && !atomic_load(&screen_locked)) {
                publish_lock_hud("idle");
                was_watching = false;
            }
            pthread_mutex_lock(&lock_watch_mutex);
            if (!atomic_load(&screen_locked) || atomic_load(&sleeping) ||
                atomic_load(&client_waiting) || !lock_pam_installed()) {
                pthread_cond_wait(&lock_watch_cond, &lock_watch_mutex);
            }
            pthread_mutex_unlock(&lock_watch_mutex);
            continue;
        }
        pthread_mutex_lock(&receipt_mutex);
        bool has_receipt = receipt_current();
        pthread_mutex_unlock(&receipt_mutex);
        if (has_receipt) {
            usleep(80000);
            continue;
        }
        FpDb db;
        if (!fp_db_read(DB_PATH, owner, &db) || !(db.flags & FP_LOCK_REQUESTED) || !db.count) {
            publish_lock_hud("disabled");
            was_watching = false;
            usleep(300000);
            continue;
        }
        if (!was_watching) {
            was_watching = true;
            publish_lock_hud("ready");
        }
        if (pthread_mutex_trylock(&hardware)) {
            usleep(60000);
            continue;
        }
        if (atomic_load(&client_waiting) || !atomic_load(&screen_locked) || atomic_load(&sleeping)) {
            pthread_mutex_unlock(&hardware);
            usleep(60000);
            continue;
        }
        LockWatch watch = {atomic_load(&power_epoch), atomic_load(&lock_epoch)};
        GfResult r = prepare_sensor(keep_watching_lock, &watch);
        GfFinger matched = {0, 0};
        if (r == GF_OK) {
            publish_lock_hud("ready");
            r = gf_verify(&engine, 30000, new_challenge(), keep_watching_lock,
                          lock_watch_progress, &watch, &matched);
        }
        last_used = now_ms();
        pthread_mutex_unlock(&hardware);

        if (r == GF_OK && keep_watching_lock(&watch) && same_owner() && console_owner() &&
            fp_db_find(&db, matched)) {
            publish_lock_hud("matched");
            pthread_mutex_lock(&receipt_mutex);
            receipt = (LockReceipt){true, owner, watch.power_epoch, watch.lock_epoch, now_ms() + LOCK_RECEIPT_MS};
            pthread_mutex_unlock(&receipt_mutex);
            syslog(LOG_NOTICE, "piano-fpd: lock-screen fingerprint matched fid=%u; submitting unlock", matched.fid);
            tap_return_key();
            // If the display was asleep, macOS may swallow the first HID keystroke solely to wake the screen.
            // Wait 450 ms and retry once if PAM has not yet consumed the hardware-verified receipt.
            usleep(450000);
            pthread_mutex_lock(&receipt_mutex);
            bool still_pending = receipt_current();
            pthread_mutex_unlock(&receipt_mutex);
            if (still_pending && atomic_load(&screen_locked) && !atomic_load(&sleeping)) {
                syslog(LOG_NOTICE, "piano-fpd: receipt still pending after wake; re-submitting unlock");
                tap_return_key();
            }
            usleep(1050000);
        } else if (r == GF_NO_MATCH) {
            publish_lock_hud("no_match");
            usleep(1400000);
            if (atomic_load(&screen_locked) && !atomic_load(&sleeping)) publish_lock_hud("ready");
        } else if (r == GF_TIMEOUT) {
            usleep(150000);
        } else if (r != GF_CANCELLED) {
            syslog(LOG_WARNING, "piano-fpd: lock_watch sensor error=%u cmd=%u qtee=%d goodix=%u",
                   r, engine.last_command, engine.last_qtee, engine.last_goodix);
            usleep(500000);
        } else {
            usleep(150000);
        }
    }
    return NULL;
}

static void *serve(void *descriptor) {
    int fd = (int)(intptr_t)descriptor;
    Task task = {.fd = fd, .epoch = atomic_load(&power_epoch), .lock_epoch = atomic_load(&lock_epoch)};
    gid_t group;
    FpRequest req;
    if (getpeereid(fd, &task.peer, &group) ||
        !fp_read_packet(fd, &req, sizeof(req), 1200)) goto done;
    FpReply reply = {.frame = FP_RESULT};
    reply.flags = (pam_installed() ? FP_PAM_INSTALLED : 0) | (lock_pam_installed() ? FP_LOCK_READY : 0);
    reply.code = same_owner() ? fp_authorize(&req, task.peer, owner) : FP_DENIED;
    if (reply.code == FP_SUCCESS && req.action == FP_CANCEL) {
        pthread_mutex_lock(&operation);
        if (active && fp_cancel_allowed(task.peer, active->actor, true)) atomic_store(&active->cancelled, true);
        else reply.code = FP_NOT_FOUND;
        pthread_mutex_unlock(&operation);
    } else if (reply.code == FP_SUCCESS && req.action == FP_PING) {
        strlcpy(reply.message, "piano-fpd is reachable.", sizeof(reply.message));
    } else if (reply.code == FP_SUCCESS && req.action == FP_LOCK_EVENT) {
        if (!console_owner()) {
            reply.code = FP_DENIED;
        } else {
            bool locked = req.value != 0;
            bool prev = atomic_exchange(&screen_locked, locked);
            if (prev != locked) {
                atomic_fetch_add(&lock_epoch, 1);
                if (!locked) {
                    invalidate_receipt();
                    publish_lock_hud("idle");
                }
            }
            wake_lock_watch();
            if (!locked) {
                unsigned cur_lock = atomic_load(&lock_epoch);
                if (refreshed_lock_epoch != cur_lock && !pthread_mutex_trylock(&hardware)) {
                    refreshed_lock_epoch = cur_lock;
                    if (engine.ready && !atomic_load(&sleeping)) (void)gf_screen(&engine, true);
                    pthread_mutex_unlock(&hardware);
                }
            }
        }
    } else if (reply.code == FP_SUCCESS) {
        if (!acquire_hardware_for_client()) reply.code = FP_BUSY;
        else {
            task.actor = (req.action == FP_SUDO_VERIFY || req.action == FP_LOCK_VERIFY) ? owner : task.peer;
            pthread_mutex_lock(&operation);
            active = &task;
            pthread_mutex_unlock(&operation);
            reply.code = perform(&task, &req, &reply);
            if ((req.action == FP_SUDO_VERIFY || req.action == FP_LOCK_VERIFY) &&
                reply.code == FP_SUCCESS && !keep_going(&task))
                reply.code = FP_CANCELLED;
            pthread_mutex_lock(&operation);
            active = NULL;
            pthread_mutex_unlock(&operation);
            last_used = now_ms();
            pthread_mutex_unlock(&hardware);
        }
    }
    (void)emit(&task, reply);
done:
    close(fd);
    atomic_fetch_sub(&clients, 1);
    return NULL;
}

static void power_changed(void *ref, io_service_t service, natural_t type, void *arg) {
    (void)ref;
    (void)service;
    switch (type) {
        case kIOMessageCanSystemSleep:
            IOAllowPowerChange(power_port, (long)arg);
            break;
        case kIOMessageSystemWillSleep:
            atomic_store(&sleeping, true);
            atomic_fetch_add(&power_epoch, 1);
            invalidate_receipt();
            if (!pthread_mutex_trylock(&hardware)) {
                if (engine.ready) (void)gf_screen(&engine, false);
                engine.ready = false;
                pthread_mutex_unlock(&hardware);
            }
            IOAllowPowerChange(power_port, (long)arg);
            break;
        case kIOMessageSystemHasPoweredOn:
            atomic_fetch_add(&power_epoch, 1);
            atomic_store(&sleeping, false);
            wake_lock_watch();
            break;
        default: break;
    }
}
static void maintain(void) {
    if (pthread_mutex_trylock(&hardware)) return;
    uint64_t now = now_ms();
    unsigned epoch = atomic_load(&power_epoch);
    FpDb db;
    bool lock_active = fp_db_read(DB_PATH, owner, &db) && (db.flags & FP_LOCK_REQUESTED) && db.count > 0;
    if (!atomic_load(&sleeping) && epoch != recovery_epoch) {
        recovery_epoch = epoch;
        if (client.connection || lock_active) {
            recovery_until = now + WAKE_WINDOW_MS;
            retry_at = now;
        }
    }
    if (!atomic_load(&sleeping) && (client.connection || lock_active) && now < recovery_until && now >= retry_at) {
        if (make_ready(NULL) == GF_OK) {
            recovery_until = 0;
            last_used = now;
        } else retry_at = now + WAKE_RETRY_MS;
    }
    if (client.connection && !atomic_load(&screen_locked) && now - last_used >= IDLE_MS && now >= recovery_until) {
        if (engine.ready && !atomic_load(&sleeping)) (void)gf_screen(&engine, false);
        piano_fp_close(&client);
        engine.ready = false;
    }
    pthread_mutex_unlock(&hardware);
}

int main(void) {
    openlog("piano-fpd", LOG_PID, LOG_AUTH);
    if (geteuid() || !storage_tree_safe() || !read_owner()) {
        syslog(LOG_ERR, "Root-owned /private/var/piano/fingerprint directory chain and owner file are required");
        return 1;
    }
    int *listeners = NULL;
    size_t count = 0;
    int error = launch_activate_socket("Fingerprint", &listeners, &count);
    if (error || count != 1) {
        syslog(LOG_ERR, "Socket activation failed: %d", error);
        free(listeners);
        return 1;
    }
    int listener = listeners[0];
    free(listeners);
    if (fcntl(listener, F_SETFD, FD_CLOEXEC) || fcntl(listener, F_SETFL, O_NONBLOCK)) return 1;
    engine.io = piano_fp_transport(&client);
    IONotificationPortRef notify = NULL;
    io_object_t registration = IO_OBJECT_NULL;
    power_port = IORegisterForSystemPower(NULL, &notify, power_changed, &registration);
    if (!power_port || !notify) {
        syslog(LOG_ERR, "Could not register for system power notifications");
        return 1;
    }
    dispatch_queue_t power_queue = dispatch_queue_create("org.unixnu.piano-fingerprint.power", DISPATCH_QUEUE_SERIAL);
    IONotificationPortSetDispatchQueue(notify, power_queue);

    pthread_t watcher;
    if (!pthread_create(&watcher, NULL, lock_watch_thread, NULL)) pthread_detach(watcher);

    for (;;) {
        struct pollfd waiting = {listener, POLLIN, 0};
        int rc = poll(&waiting, 1, 1000);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0 || (waiting.revents & (POLLERR | POLLHUP | POLLNVAL))) return 1;
        if (rc > 0) {
            int fd = accept(listener, NULL, NULL), on = 1;
            if (fd >= 0) {
                if (atomic_load(&clients) >= MAX_CLIENTS || fcntl(fd, F_SETFD, FD_CLOEXEC) ||
                    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on))) close(fd);
                else {
                    pthread_t thread;
                    atomic_fetch_add(&clients, 1);
                    if (!pthread_create(&thread, NULL, serve, (void *)(intptr_t)fd)) pthread_detach(thread);
                    else { close(fd); atomic_fetch_sub(&clients, 1); }
                }
            }
        }
        maintain();
    }
}
