// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "piano_fp_db.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { DB_VERSION = 1, DB_FLAGS = FP_SUDO_ENABLED | FP_LOCK_REQUESTED };
_Static_assert(sizeof(FpRecord) == 76 && sizeof(FpDb) == 776, "DB layout");

static bool same_finger(GfFinger a, GfFinger b) {
    return a.gid == b.gid && a.fid == b.fid;
}
bool fp_db_valid(const FpDb *db, uid_t owner) {
    if (owner < 500 || owner == (uid_t)-1 || db->owner != owner ||
        db->version != DB_VERSION || db->count > GF_MAX_FINGERS || (db->flags & ~DB_FLAGS))
        return false;
    for (size_t i = 0; i < db->count; ++i) {
        const FpRecord *r = &db->records[i];
        if (r->uid != owner || r->id.gid != GF_GROUP || !r->id.fid ||
            !r->name[0] || !fp_name_valid(r->name)) return false;
        for (size_t j = 0; j < i; ++j) if (same_finger(db->records[j].id, r->id)) return false;
    }
    const FpRecord empty = {0};
    for (size_t i = db->count; i < GF_MAX_FINGERS; ++i)
        if (memcmp(&db->records[i], &empty, sizeof(empty))) return false;
    return true;
}
bool fp_db_read(const char *path, uid_t owner, FpDb *db) {
    *db = (FpDb){.version = DB_VERSION, .owner = owner};
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT && fp_db_valid(db, owner);
    struct stat st;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_uid &&
              st.st_nlink == 1 && (st.st_mode & 0777) == 0600 && st.st_size == sizeof(*db);
    size_t offset = 0;
    while (ok && offset < sizeof(*db)) {
        ssize_t n = read(fd, (uint8_t *)db + offset, sizeof(*db) - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) ok = false;
        else offset += (size_t)n;
    }
    close(fd);
    return ok && fp_db_valid(db, owner);
}
bool fp_db_write(const char *path, const FpDb *db) {
    if (!fp_db_valid(db, db->owner)) return false;
    char temporary[1024];
    int len = snprintf(temporary, sizeof(temporary), "%s.XXXXXX", path);
    if (len < 0 || (size_t)len >= sizeof(temporary)) return false;
    int fd = mkstemp(temporary);
    if (fd < 0) return false;
    size_t offset = 0;
    while (offset < sizeof(*db)) {
        ssize_t n = write(fd, (const uint8_t *)db + offset, sizeof(*db) - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        offset += (size_t)n;
    }
    bool ok = offset == sizeof(*db) && !fchmod(fd, 0600) && !fsync(fd);
    if (close(fd)) ok = false;
    if (ok) ok = !rename(temporary, path);
    if (!ok) unlink(temporary);
    return ok;
}
FpRecord *fp_db_find(FpDb *db, GfFinger id) {
    for (size_t i = 0; i < db->count; ++i)
        if (same_finger(db->records[i].id, id)) return &db->records[i];
    return NULL;
}
void fp_db_remove(FpDb *db, size_t index) {
    if (index >= db->count) return;
    --db->count;
    memmove(&db->records[index], &db->records[index + 1],
            (db->count - index) * sizeof(db->records[0]));
    db->records[db->count] = (FpRecord){0};
    if (!db->count) db->flags &= ~FP_SUDO_ENABLED;
}
bool fp_db_reconcile(FpDb *db, const GfFinger *actual, size_t count) {
    bool changed = false;
    for (size_t i = db->count; i > 0; --i) {
        size_t n = 0;
        while (n < count && !same_finger(db->records[i - 1].id, actual[n])) ++n;
        if (n == count) {
            fp_db_remove(db, i - 1);
            changed = true;
        }
    }
    return changed;
}
