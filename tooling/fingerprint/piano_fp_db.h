// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_FP_DB_H
#define PIANO_FP_DB_H
#include "piano_gfpia.h"
#include "piano_ipc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t uid;
    GfFinger id;
    char name[FP_NAME_BYTES];
} FpRecord;
typedef struct {
    uint32_t version, owner, flags, count;
    FpRecord records[GF_MAX_FINGERS];
} FpDb;

bool fp_db_valid(const FpDb *, uid_t);
bool fp_db_read(const char *, uid_t, FpDb *);
bool fp_db_write(const char *, const FpDb *);
FpRecord *fp_db_find(FpDb *, GfFinger);
void fp_db_remove(FpDb *, size_t);
bool fp_db_reconcile(FpDb *, const GfFinger *, size_t);

#ifdef __cplusplus
}
#endif
#endif
