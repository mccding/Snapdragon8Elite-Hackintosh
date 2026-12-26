// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "piano_gfpia.h"
#include <stdlib.h>
#include <string.h>

enum {
    DETECT = 1000, INIT = 1001, INIT_DONE = 1005, PRE_ENROLL = 1006, ENROLL = 1007,
    POST_ENROLL = 1008, CANCEL = 1009, AUTH = 1010, SAVE = 1012, REMOVE = 1013,
    GROUP = 1014, LIST = 1015, IRQ = 1016, SCREEN_ON = 1017, SCREEN_OFF = 1018,
    MODEL = 1113, COMMON = 0x6c
};
static const struct {
    uint32_t command, size, chunk;
    const char *path;
} initialization[] = {
    {DETECT, 0x280, 0, "init/payload-1000.bin"},
    {INIT, 0x168, 0, "init/payload-1001.bin"},
    {MODEL, 0x7d014, 0, "init/payload-1113-asp-0.bin"},
    {MODEL, 0x7d014, 1, "init/payload-1113-asp-1.bin"},
    {MODEL, 0x7d014, 2, "init/payload-1113-asp-2.bin"},
    {MODEL, 0x7d014, 0, "init/payload-1113-palm-0.bin"},
    {MODEL, 0x7d014, 1, "init/payload-1113-palm-1.bin"},
    {MODEL, 0x7d014, 2, "init/payload-1113-palm-2.bin"},
    {INIT_DONE, 0x74, 0, "init/payload-1005.bin"},
    {GROUP, 0x270, 0, "init/payload-1014.bin"}
};

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t get64(const uint8_t *p) {
    return get32(p) | (uint64_t)get32(p + 4) << 32;
}
static void put32(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(value >> (8 * i));
}
static void put64(uint8_t *p, uint64_t value) {
    put32(p, (uint32_t)value);
    put32(p + 4, (uint32_t)(value >> 32));
}
static GfResult rpc(GfEngine *e, uint32_t selector, const void *in, size_t in_size,
                    void *out, size_t out_size) {
    memset(out, 0, out_size);
    e->last_io = e->io.call(e->io.ctx, selector, in, in_size, out, out_size);
    if (!e->last_io) return GF_OK;
    e->ready = false;
    return GF_IO;
}
static bool qtee_ok(GfEngine *e, PianoFpQteeStatus qtee) {
    e->last_scm = qtee.scmStatus;
    e->last_qtee = qtee.qteeResult;
    return !e->last_scm && !e->last_qtee;
}
GfResult gf_info(GfEngine *e, PianoFpInfo *info) {
    GfResult r = rpc(e, PianoFpGetInfo, NULL, 0, info, sizeof(*info));
    if (r == GF_OK && (info->abiVersion != PIANO_FP_ABI_VERSION ||
                      info->maxPayloadBytes < PIANO_FP_PAYLOAD_MAX)) return GF_PROTOCOL;
    return r;
}
static GfResult send(GfEngine *e, uint32_t command, uint8_t *p, uint32_t size) {
    PianoFpSendRequestData req = {
        (uintptr_t)p, (uintptr_t)p, e->io.local_ms(e->io.ctx), command, size
    };
    PianoFpSendResponse output;
    e->last_command = command;
    e->last_goodix = 0;
    e->last_refusal = 0;
    GfResult r = rpc(e, PianoFpSendRequest, &req, sizeof(req), &output, sizeof(output));
    bool qtee = qtee_ok(e, output.qtee);
    if (r != GF_OK) return r;
    e->last_goodix = output.commandStatus;
    e->last_refusal = output.refusalStatus;
    if (!qtee || output.refusalStatus || output.responseBytes != 0x40 ||
        output.payloadBytes != size || !output.qtee.ready) {
        e->ready = false;
        return GF_IO;
    }
    if (p[0]) {
        e->ready = false;
        return GF_STALE;
    }
    return GF_OK;
}
static GfResult command(GfEngine *e, uint32_t id, uint8_t *p, uint32_t size) {
    GfResult r = send(e, id, p, size);
    return r == GF_OK && e->last_goodix ? GF_DEVICE : r;
}
static GfResult empty_command(GfEngine *e, uint32_t id) {
    uint8_t p[COMMON] = {0};
    return command(e, id, p, sizeof(p));
}

static GfResult rearm(GfEngine *e) {
    GfResult r = rpc(e, PianoFpIrqRearm, NULL, 0, &e->irq, sizeof(e->irq));
    if (r != GF_OK) return r;
    if (e->irq.generation != e->generation || !(e->irq.flags & PianoFpIrqArmed)) {
        e->ready = false;
        return GF_STALE;
    }
    return GF_OK;
}
static bool current(const GfEngine *e, const PianoFpInfo *info) {
    uint32_t required = PianoFpPowered | PianoFpSensorReady | PianoFpQteeReady | PianoFpControllerReady;
    return e->generation == info->generation && e->controller == info->controller &&
        (info->state & (required | PianoFpTransportFaulted)) == required;
}
GfResult gf_screen(GfEngine *e, bool on) {
    if (!e->ready) return GF_STALE;
    GfResult r = empty_command(e, on ? SCREEN_ON : SCREEN_OFF);
    if (r != GF_OK) e->ready = false;
    return r;
}

static GfResult load(GfEngine *e, const uint8_t *image, uint32_t bytes) {
    PianoFpLoadRequest req = {(uintptr_t)image, bytes, 0};
    PianoFpLoadResponse response;
    GfResult r = rpc(e, PianoFpLoadTa, &req, sizeof(req), &response, sizeof(response));
    bool qtee = qtee_ok(e, response.qtee);
    if (r != GF_OK) return r;
    if (!qtee || !response.qtee.ready || !response.controller) return GF_DEVICE;
    e->controller = response.controller;
    return GF_OK;
}
static GfResult init_payload(GfEngine *e, unsigned index) {
    uint8_t *p = NULL;
    uint32_t size = 0;
    uint32_t id = initialization[index].command;
    e->last_command = id;
    if (!e->io.read_asset(e->io.ctx, initialization[index].path, initialization[index].size, &p, &size))
        return GF_IO;
    GfResult r = GF_PROTOCOL;
    if (size != initialization[index].size || get32(p + 0x44) != index) goto done;
    if (id == DETECT && p[0x278] != 4) goto done;
    if (id == MODEL && (get32(p + 0x7d008) != initialization[index].chunk ||
                        get32(p + 0x7d00c) != 0x124ff4 || get32(p + 0x7d010) != 1111)) goto done;
    if (id == GROUP && (get32(p + 0x6c) != GF_GROUP ||
                        memcmp(p + 0x70, "/data/vendor_de/0/fpdata", sizeof("/data/vendor_de/0/fpdata")))) goto done;
    r = command(e, id, p, size);
    if (r == GF_OK && id == DETECT) {
        e->chip = p[0x70];
        if (e->chip != 0x31) r = GF_PROTOCOL;
    }
done:
    free(p);
    return r;
}
GfResult gf_init(GfEngine *e, GfContinue go, void *ctx) {
    if (go && !go(ctx)) return GF_CANCELLED;
    PianoFpInfo info;
    GfResult r = gf_info(e, &info);
    if (r != GF_OK) return r;
    if (e->ready && current(e, &info)) return GF_OK;
    e->ready = e->active = false;
    e->controller = e->chip = e->last_command = e->last_goodix = 0;
    e->last_scm = e->last_qtee = e->last_refusal = 0;
    PianoFpQteeStatus status;
    PianoFpStorageConfig storage = {PianoFpListenerFs | PianoFpListenerGpfs, 0, PIANO_FP_STORAGE_DEFAULT};
    r = rpc(e, PianoFpConfigureStorage, &storage, sizeof(storage), &status, sizeof(status));
    if (r != GF_OK) return r;
    // Configure returns the previous transport status, which probe supersedes.
    r = rpc(e, PianoFpQteeProbe, NULL, 0, &status, sizeof(status));
    if (r != GF_OK) return r;
    if (!qtee_ok(e, status) || !status.invokeAvailable) return GF_DEVICE;
    r = rpc(e, PianoFpQteeInit, NULL, 0, &status, sizeof(status));
    if (r != GF_OK) return r;
    if (!qtee_ok(e, status) || !status.ready || status.listenerMask != storage.listenerMask) return GF_DEVICE;

    if (go && !go(ctx)) return GF_CANCELLED;
    // Pulse GPIO 73 reset BEFORE loading gfpia.mdt: the kext drops any active
    // TA controller on reset, which unloads gfpia if it is the sole reference.
    PianoFpResetRequest reset = {PianoFpResetPulse, 0};
    r = rpc(e, PianoFpReset, &reset, sizeof(reset), &e->irq, sizeof(e->irq));
    if (r != GF_OK) return r;
    e->generation = e->irq.generation;

    r = load(e, NULL, 0);
    if (r == GF_DEVICE && !e->last_scm && (e->last_qtee == 2 || e->last_qtee == 0x17)) {
        uint8_t *image = NULL;
        uint32_t bytes = 0;
        if (!e->io.read_asset(e->io.ctx, "firmware/gfpia.mdt", PIANO_FP_IMAGE_MAX, &image, &bytes))
            return GF_IO;
        r = bytes >= 64 ? load(e, image, bytes) : GF_PROTOCOL;
        free(image);
    }
    if (r != GF_OK) return r;
    for (unsigned i = 0; i < sizeof(initialization) / sizeof(*initialization); ++i) {
        if (go && !go(ctx)) return GF_CANCELLED;
        r = init_payload(e, i);
        if (r != GF_OK) return r;
    }
    r = empty_command(e, SCREEN_ON);
    if (r == GF_OK) r = rearm(e);
    if (r == GF_OK) r = gf_info(e, &info);
    if (r == GF_OK && !current(e, &info)) r = GF_STALE;
    e->ready = r == GF_OK;
    return r;
}

static GfResult wait_irq(GfEngine *e, uint32_t timeout) {
    PianoFpIrqWaitRequest req = {e->irq.count, timeout};
    GfResult r = rpc(e, PianoFpIrqWait, &req, sizeof(req), &e->irq, sizeof(e->irq));
    if (r == GF_OK && (e->irq.generation != e->generation ||
                       !(e->irq.flags & (PianoFpIrqArmed | PianoFpIrqChanged)))) {
        e->ready = false;
        return GF_STALE;
    }
    return r;
}
GfResult gf_probe_irq(GfEngine *e, uint32_t timeout, PianoFpIrqStatus *out) {
    if (!e->ready) return GF_STALE;
    if (timeout > PIANO_FP_IRQ_WAIT_MAX_MS) return GF_PROTOCOL;
    GfResult r = rearm(e);
    if (r == GF_OK) r = wait_irq(e, timeout);
    if (r == GF_OK) {
        *out = e->irq;
        if (!(e->irq.flags & PianoFpIrqArmed)) r = rearm(e);
    }
    return r;
}

GfResult gf_list(GfEngine *e, GfFinger fingers[GF_MAX_FINGERS], size_t *count) {
    *count = 0;
    if (!e->ready) return GF_STALE;
    uint8_t p[0xc0] = {0};
    GfResult r = command(e, LIST, p, sizeof(p));
    if (r != GF_OK) return r;
    if (get32(p + 0x6c) > GF_MAX_FINGERS) return GF_PROTOCOL;
    for (unsigned i = 0; i < GF_MAX_FINGERS; ++i) {
        GfFinger id = {get32(p + 0x70 + 4 * i), get32(p + 0x98 + 4 * i)};
        if (!id.fid) continue;
        for (size_t n = 0; n < *count; ++n)
            if (id.gid == fingers[n].gid && id.fid == fingers[n].fid) return GF_PROTOCOL;
        fingers[(*count)++] = id;
    }
    return GF_OK;
}
GfResult gf_delete(GfEngine *e, GfFinger id) {
    if (!e->ready) return GF_STALE;
    if (!id.fid || id.gid != GF_GROUP) return GF_PROTOCOL;
    uint8_t p[0xcc] = {0};
    put32(p + 0x6c, id.gid);
    put32(p + 0x70, id.fid);
    return command(e, REMOVE, p, sizeof(p));
}
GfResult gf_delete_all(GfEngine *e) {
    GfFinger ids[GF_MAX_FINGERS];
    size_t count;
    GfResult r = gf_list(e, ids, &count);
    for (size_t i = 0; r == GF_OK && i < count; ++i) r = gf_delete(e, ids[i]);
    return r;
}
GfResult gf_cancel(GfEngine *e) {
    if (!e->active) return GF_OK;
    e->active = false;
    e->pending = (GfEvent){0};
    if (!e->ready) return GF_STALE;
    GfResult r = empty_command(e, CANCEL);
    if (r != GF_OK) e->ready = false;
    return r;
}

static GfEvent irq_event(const uint8_t *p, uint32_t error, bool enrollment) {
    uint32_t mask = get32(p + 0x6c);
    uint32_t operation = get32(p + 0x70);
    GfEvent event = {GF_EVENT_NONE, error, p[0x88] | (uint32_t)p[0x89] << 8,
                     {get32(p + 0x80), get32(p + 0x84)}};
    if (mask & 0x80) {
        if (enrollment && operation == 0)
            event.kind = error ? GF_EVENT_RETRY : event.remaining ? GF_EVENT_PROGRESS : GF_EVENT_ENROLLED;
        else if (!enrollment && (operation == 1 || operation == 2)) {
            if (!error) event.kind = event.finger.fid ? GF_EVENT_MATCH : GF_EVENT_RETRY;
            else event.kind = error == 1006 || error == 1064 ? GF_EVENT_NO_MATCH : GF_EVENT_RETRY;
        } else if (error) event.kind = GF_EVENT_RETRY;
    } else if (mask & 2) event.kind = GF_EVENT_DOWN;
    else if (mask & 4) event.kind = GF_EVENT_UP;
    return event;
}
static bool challenge_matches(const uint8_t *p, uint64_t challenge) {
    // Check the hw_auth_token_t (0x2ac..0x2f1) fields returned directly by GFPIA:
    // version == 0, full 64-bit challenge match, non-zero authenticator_id, and
    // authenticator_type either 0 (macOS without KeyMint TA, where gfpia.mdt leaves
    // authenticator_type and the 32-byte HMAC zeroed) or HW_AUTH_FINGERPRINT (BE 2).
    // This is not independent verification of the token MAC by KeyMint.
    if (!challenge) return true;
    const uint32_t auth_type = get32(p + 0x2c5);
    if (p[0x2ac] != 0 || get64(p + 0x2ad) != challenge || get64(p + 0x2bd) == 0)
        return false;
    return auth_type == 0 || auth_type == 0x02000000;
}
static GfResult service_irq(GfEngine *e, bool enrollment, uint64_t challenge,
                            GfContinue go, void *ctx, uint64_t deadline) {
    uint8_t *p = e->irq_payload;
    memset(p, 0, GF_IRQ_BYTES);
    put32(p + 0x98, 1);
    put32(p + 0xa8, 0x200);
    for (unsigned round = 0; round < 32; ++round) {
        if (go && !go(ctx)) return GF_CANCELLED;
        if (e->io.monotonic_ms(e->io.ctx) >= deadline) return GF_TIMEOUT;
        GfResult r = send(e, IRQ, p, GF_IRQ_BYTES);
        if (r != GF_OK) return r;
        GfEvent event = irq_event(p, e->last_goodix, enrollment);
        if (event.kind == GF_EVENT_MATCH && !challenge_matches(p, challenge)) return GF_PROTOCOL;
        if (event.kind != GF_EVENT_NONE && e->pending.kind <= GF_EVENT_UP) e->pending = event;
        uint32_t step = get32(p + 0x98);
        if (step == 8) memset(p + 0x2f4, 0, 0x5a20);
        if (step != 2 && step != 4 && step != 5 && step != 8)
            return step == 1 || step == 3 || step == 6 || step == 7 ? GF_OK : GF_PROTOCOL;
    }
    return GF_PROTOCOL;
}
static GfResult capture(GfEngine *e, bool enrollment, uint64_t challenge, unsigned timeout,
                        GfContinue go, GfProgress progress, void *ctx, GfFinger *id) {
    uint64_t deadline = e->io.monotonic_ms(e->io.ctx) + timeout;
    e->suppressed = false;
    e->high_services = 0;
    e->pending = (GfEvent){0};
    for (;;) {
        if (go && !go(ctx)) return GF_CANCELLED;
        uint64_t now = e->io.monotonic_ms(e->io.ctx);
        if (now >= deadline) return GF_TIMEOUT;
        uint64_t remaining = deadline - now;
        GfResult r = wait_irq(e, remaining < 200 ? (uint32_t)remaining : 200);
        if (r != GF_OK) return r;
        if (!e->irq.level || (e->irq.flags & PianoFpIrqChanged)) {
            e->suppressed = false;
            e->high_services = 0;
        }
        if (!(e->irq.flags & PianoFpIrqChanged) && (!e->irq.level || e->suppressed)) continue;
        bool latched_edge;
        do {
            uint32_t count = e->irq.count;
            r = service_irq(e, enrollment, challenge, go, ctx, deadline);
            if (r != GF_OK) return r;
            r = rearm(e);
            if (r != GF_OK) return r;
            latched_edge = e->irq.count != count;
            if (latched_edge) e->high_services = 0;
            else ++e->high_services;
            e->suppressed = e->high_services >= 4;
            // Report at most one result per service. Leave a terminal result
            // held until the rearm confirms the controller generation.
            GfEvent event = e->pending;
            e->pending = (GfEvent){0};
            if (event.kind != GF_EVENT_NONE && progress) progress(ctx, event);
            if (go && !go(ctx)) return GF_CANCELLED;
            if (event.kind == GF_EVENT_NO_MATCH) return GF_NO_MATCH;
            if (event.kind == GF_EVENT_ENROLLED || event.kind == GF_EVENT_MATCH) {
                if (event.finger.gid != GF_GROUP || !event.finger.fid) return GF_PROTOCOL;
                *id = event.finger;
                return GF_OK;
            }
        } while ((e->irq.level || latched_edge) && !e->suppressed);
    }
}
static GfResult finish_operation(GfEngine *e, GfResult r) {
    // Keep the original failure diagnostics across the cleanup command.
    uint32_t command_id = e->last_command, goodix = e->last_goodix;
    int32_t io = e->last_io, scm = e->last_scm, qtee = e->last_qtee, refusal = e->last_refusal;
    GfResult cancelled = gf_cancel(e);
    if (r != GF_OK) {
        e->last_command = command_id;
        e->last_goodix = goodix;
        e->last_io = io;
        e->last_scm = scm;
        e->last_qtee = qtee;
        e->last_refusal = refusal;
        return r;
    }
    return cancelled;
}
GfResult gf_enroll(GfEngine *e, unsigned timeout, GfContinue go, GfProgress progress,
                   void *ctx, GfFinger *id) {
    GfFinger listed[GF_MAX_FINGERS];
    size_t count;
    GfResult r = gf_cancel(e);
    if (r == GF_OK) r = gf_list(e, listed, &count);
    if (r != GF_OK) return r;
    if (count == GF_MAX_FINGERS) return GF_FULL;
    if (go && !go(ctx)) return GF_CANCELLED;
    r = rearm(e);
    if (r != GF_OK) return r;
    uint8_t pre[0x78] = {0}, enroll[0xbc] = {0};
    e->active = true;
    r = command(e, PRE_ENROLL, pre, sizeof(pre));
    if (r == GF_OK) {
        memcpy(enroll + 0x77, pre + 0x70, 8);
        r = command(e, ENROLL, enroll, sizeof(enroll));
    }
    if (r == GF_OK) r = capture(e, true, 0, timeout, go, progress, ctx, id);
    if (r == GF_OK) {
        for (size_t i = 0; i < count; ++i)
            if (listed[i].gid == id->gid && listed[i].fid == id->fid) r = GF_PROTOCOL;
    }
    if (r == GF_OK) r = empty_command(e, POST_ENROLL);
    if (r == GF_OK && go && !go(ctx)) r = GF_CANCELLED;
    if (r == GF_OK) {
        uint8_t save[0x78] = {0};
        put32(save + 0x6c, id->gid);
        put32(save + 0x70, id->fid);
        r = command(e, SAVE, save, sizeof(save));
    }
    if (r == GF_OK) {
        e->active = false;
        return GF_OK;
    }
    return finish_operation(e, r);
}
GfResult gf_verify(GfEngine *e, unsigned timeout, uint64_t challenge, GfContinue go,
                   GfProgress progress, void *ctx, GfFinger *id) {
    if (!e->ready) return GF_STALE;
    if (go && !go(ctx)) return GF_CANCELLED;
    GfResult r = gf_cancel(e);
    if (r == GF_OK) r = rearm(e);
    if (r != GF_OK) return r;
    uint8_t auth[0x80] = {0};
    put64(auth + 0x70, challenge);
    put32(auth + 0x78, UINT32_MAX);
    e->active = true;
    r = command(e, AUTH, auth, sizeof(auth));
    if (r == GF_OK) r = capture(e, false, challenge, timeout, go, progress, ctx, id);
    // Avoid retaining a hardware authentication token in daemon memory.
    volatile uint8_t *p = e->irq_payload + 0x2ac;
    for (unsigned i = 0; i < 0x45; ++i) p[i] = 0;
    return finish_operation(e, r);
}
