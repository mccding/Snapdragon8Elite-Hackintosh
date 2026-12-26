// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "piano_ipc.h"
#include <string.h>

_Static_assert(sizeof(FpRequest) == 84 && sizeof(FpReply) == 284, "IPC layout");

// Canonical zero padding and well-formed UTF-8, disallowing control characters.
bool fp_name_valid(const char name[FP_NAME_BYTES]) {
    const uint8_t *p = (const uint8_t *)name;
    for (size_t i = 0; i < FP_NAME_BYTES;) {
        uint32_t scalar = p[i++];
        if (!scalar) {
            for (; i < FP_NAME_BYTES; ++i) if (p[i]) return false;
            return true;
        }
        if (scalar >= 0x80) {
            unsigned extra;
            uint32_t minimum;
            if (scalar >= 0xc2 && scalar <= 0xdf) {
                extra = 1; minimum = 0x80; scalar &= 0x1f;
            } else if (scalar >= 0xe0 && scalar <= 0xef) {
                extra = 2; minimum = 0x800; scalar &= 0x0f;
            } else if (scalar >= 0xf0 && scalar <= 0xf4) {
                extra = 3; minimum = 0x10000; scalar &= 7;
            } else return false;
            if (i + extra >= FP_NAME_BYTES) return false;
            while (extra--) {
                if ((p[i] & 0xc0) != 0x80) return false;
                scalar = (scalar << 6) | (p[i++] & 0x3f);
            }
            if (scalar < minimum) return false;
        }
        if (scalar < 0x20 || (scalar >= 0x7f && scalar <= 0x9f) ||
            (scalar >= 0xd800 && scalar <= 0xdfff) || scalar > 0x10ffff ||
            (scalar >= 0x2028 && scalar <= 0x202e) || (scalar >= 0x2066 && scalar <= 0x2069))
            return false;
    }
    return false;
}

FpCode fp_authorize(const FpRequest *req, uid_t peer, uid_t owner) {
    if (req->version != FP_VERSION || req->action < FP_PING || req->action > FP_LOCK_VERIFY ||
        !fp_name_valid(req->name)) return FP_INVALID;
    FpAction action = (FpAction)req->action;
    bool pam_auth = action == FP_SUDO_CHECK || action == FP_SUDO_VERIFY || action == FP_LOCK_VERIFY;
    bool uses_id = action == FP_DELETE || action == FP_RENAME;
    bool uses_name = action == FP_ENROLL || action == FP_RENAME;
    bool uses_value = action == FP_SUDO_SET || action == FP_LOCK_SET || action == FP_LOCK_EVENT || action == FP_LOCK_VERIFY;
    if ((!pam_auth && req->uid) || uses_id != (req->fid != 0) || (!uses_name && req->name[0]) ||
        (action == FP_RENAME && !req->name[0]) || (!uses_value && req->value) || req->value > 1)
        return FP_INVALID;
    if (owner < 500 || owner == (uid_t)-1) return FP_DENIED;
    if (pam_auth) return peer == 0 && req->uid == owner ? FP_SUCCESS : FP_DENIED;
    if (peer == owner || (peer == 0 && (action == FP_PING || action == FP_STATUS ||
                                         action == FP_INIT || action == FP_PROBE_IRQ || action == FP_CANCEL)))
        return FP_SUCCESS;
    return FP_DENIED;
}
bool fp_cancel_allowed(uid_t peer, uid_t actor, bool active) {
    return active && peer == actor;
}
