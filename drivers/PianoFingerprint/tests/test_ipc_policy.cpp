// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "piano_fp_db.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <unistd.h>

static constexpr uid_t owner = 501;
static constexpr uid_t other = 502;
static constexpr uid_t root = 0;

static void permissions() {
    FpRequest req{};
    req.version = FP_VERSION;
    for (unsigned action = FP_PING; action <= FP_LOCK_VERIFY; ++action) {
        req.action = action;
        bool privileged = action == FP_SUDO_CHECK || action == FP_SUDO_VERIFY || action == FP_LOCK_VERIFY;
        req.uid = privileged ? owner : 0;
        req.fid = (action == FP_DELETE || action == FP_RENAME) ? 1 : 0;
        std::memset(req.name, 0, sizeof(req.name));
        if (action == FP_RENAME) std::strcpy(req.name, "Index");
        bool root_allowed = privileged || action == FP_PING || action == FP_STATUS ||
            action == FP_INIT || action == FP_PROBE_IRQ || action == FP_CANCEL;
        assert(fp_authorize(&req, other, owner) == FP_DENIED);
        assert((fp_authorize(&req, owner, owner) == FP_SUCCESS) == !privileged);
        assert((fp_authorize(&req, root, owner) == FP_SUCCESS) == root_allowed);
        assert(fp_authorize(&req, owner, 0) == FP_DENIED);
    }
    req.action = FP_SUDO_VERIFY;
    req.uid = other;
    assert(fp_authorize(&req, root, owner) == FP_DENIED);
    req.action = FP_LOCK_VERIFY;
    assert(fp_authorize(&req, root, owner) == FP_DENIED);
    req.uid = owner;
    req.fid = 1;
    assert(fp_authorize(&req, root, owner) == FP_INVALID);
    req.fid = 0;
    req.value = 1;
    assert(fp_authorize(&req, root, owner) == FP_SUCCESS);
    req.value = 2;
    assert(fp_authorize(&req, root, owner) == FP_INVALID);
    req.value = 0;
    std::strcpy(req.name, "Index");
    assert(fp_authorize(&req, root, owner) == FP_INVALID);
    assert(fp_cancel_allowed(owner, owner, true));
    assert(!fp_cancel_allowed(other, owner, true));
    assert(!fp_cancel_allowed(owner, owner, false));
}
static void framing() {
    FpRequest req{};
    req.version = FP_VERSION;
    req.action = FP_ENROLL;
    std::strcpy(req.name, "拇指");
    assert(fp_authorize(&req, owner, owner) == FP_SUCCESS);
    req.uid = owner;
    assert(fp_authorize(&req, owner, owner) == FP_INVALID);
    req.uid = 0;
    req.action = FP_DELETE;
    assert(fp_authorize(&req, owner, owner) == FP_INVALID);
    std::memset(req.name, 'a', sizeof(req.name));
    assert(!fp_name_valid(req.name));
    std::memset(req.name, 0, sizeof(req.name));
    req.name[1] = 'a';
    assert(!fp_name_valid(req.name));
    for (const char *bad : {"\xc0\x80", "\xe2\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\n", "\xe2\x80\xae"}) {
        std::memset(req.name, 0, sizeof(req.name));
        std::strcpy(req.name, bad);
        assert(!fp_name_valid(req.name));
    }
    req = {};
    req.action = FP_STATUS;
    assert(fp_authorize(&req, owner, owner) == FP_INVALID);
    req.version = FP_VERSION;
    req.action = 0xffffffff;
    assert(fp_authorize(&req, owner, owner) == FP_INVALID);
    req.action = FP_LOCK_EVENT;
    req.value = 2;
    assert(fp_authorize(&req, owner, owner) == FP_INVALID);
}
static void metadata() {
    FpDb db{};
    db.version = 1;
    db.owner = owner;
    db.flags = FP_SUDO_ENABLED;
    db.count = 2;
    db.records[0] = FpRecord{owner, {0, 37}, "Index"};
    db.records[1] = FpRecord{owner, {0, 42}, "Thumb"};
    assert(fp_db_valid(&db, owner));
    assert(!fp_db_valid(&db, other));
    assert(!fp_db_find(&db, {0, 109}));
    assert(fp_db_find(&db, {0, 42}) == &db.records[1]);
    const GfFinger actual[] = {{0, 109}, {0, 42}};
    assert(fp_db_reconcile(&db, actual, 2));
    assert(db.count == 1 && db.records[0].id.fid == 42 && !db.records[1].id.fid);
    assert(!fp_db_reconcile(&db, actual, 2));
    assert(db.flags == FP_SUDO_ENABLED);
    fp_db_remove(&db, 0);
    assert(db.count == 0 && db.flags == 0 && fp_db_valid(&db, owner));
    db.records[1].id.fid = 3;
    assert(!fp_db_valid(&db, owner));
    db = {};
    db.version = 1;
    db.owner = owner;
    db.flags = FP_LOCK_READY;
    assert(!fp_db_valid(&db, owner));
}
static void files() {
    char temp[] = "/tmp/piano-fp-test.XXXXXX";
    assert(mkdtemp(temp));
    char path[256], link[256];
    std::snprintf(path, sizeof(path), "%s/db", temp);
    std::snprintf(link, sizeof(link), "%s/link", temp);
    FpDb db{}, copy{};
    assert(fp_db_read(path, owner, &db));
    db.count = 1;
    db.records[0] = FpRecord{owner, {0, 5}, "Index"};
    assert(fp_db_write(path, &db));
    if (geteuid() == 0) {
        assert(fp_db_read(path, owner, &copy));
        assert(!std::memcmp(&copy, &db, sizeof(db)));
    } else {
        assert(!fp_db_read(path, owner, &copy)); // Root ownership is mandatory.
    }
    assert(!symlink(path, link));
    assert(!fp_db_read(link, owner, &copy));
    assert(!unlink(link));
    assert(!unlink(path));
    assert(!rmdir(temp));
}
int main() {
    permissions();
    framing();
    metadata();
    files();
    std::puts("PASS test_ipc_policy");
}
