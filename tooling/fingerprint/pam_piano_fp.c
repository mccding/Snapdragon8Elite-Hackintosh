// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "piano_ipc.h"
#include <bsm/audit.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <security/pam_modules.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { pam_handle_t *handle; int flags; } Prompt;

static void hint(const FpReply *frame, void *opaque) {
    const Prompt *prompt = opaque;
    if (frame->frame != FP_PROMPT || (prompt->flags & PAM_SILENT)) return;
    const void *item = NULL;
    if (pam_get_item(prompt->handle, PAM_CONV, &item) != PAM_SUCCESS || !item) return;
    const struct pam_conv *conv = item;
    if (!conv->conv) return;
    const struct pam_message message = {PAM_TEXT_INFO, "Touch the fingerprint sensor to authenticate…"};
    const struct pam_message *messages[] = {&message};
    struct pam_response *response = NULL;
    (void)conv->conv(1, messages, &response, conv->appdata_ptr);
    if (response) {
        free(response->resp);
        free(response);
    }
}

PAM_EXTERN int pam_sm_authenticate(pam_handle_t *handle, int flags, int argc, const char **argv) {
    (void)argc; (void)argv;
    const void *service = NULL, *user = NULL, *invoker = NULL;
    uid_t caller = getuid();
    if (geteuid() || pam_get_item(handle, PAM_SERVICE, &service) != PAM_SUCCESS || !service)
        return PAM_IGNORE;
    bool lock = !strcmp(service, "screensaver") || !strcmp(service, "screensaver_new");
    uint32_t lock_value = 0;
    if (lock) {
        const void *tok = NULL;
        if (pam_get_item(handle, PAM_AUTHTOK, &tok) != PAM_SUCCESS) return PAM_IGNORE;
        if (tok && ((const char *)tok)[0]) {
            const char *s = (const char *)tok;
            if (s[0] == ' ' && s[1] == '\0') lock_value = 1;
            else return PAM_IGNORE;
        }
    } else if (strcmp(service, "sudo") && strcmp(service, "sudo_local")) {
        return PAM_IGNORE;
    } else {
        const void *rhost = NULL;
        if (pam_get_item(handle, PAM_RHOST, &rhost) == PAM_SUCCESS && rhost && ((const char *)rhost)[0])
            return PAM_IGNORE;
        struct auditinfo_addr aia;
        memset(&aia, 0, sizeof(aia));
        if (getaudit_addr(&aia, sizeof(aia)) != 0 ||
            (aia.ai_flags & AU_SESSION_FLAG_IS_REMOTE) ||
            !(aia.ai_flags & AU_SESSION_FLAG_HAS_GRAPHIC_ACCESS))
            return PAM_IGNORE;
    }
    if (pam_get_item(handle, PAM_USER, &user) != PAM_SUCCESS || !user) return PAM_IGNORE;
    if (pam_get_item(handle, PAM_RUSER, &invoker) != PAM_SUCCESS) return PAM_IGNORE;
    // Some sudo builds run PAM with all three UIDs set to root. In that
    // case the trusted sudo PAM caller must supply its invoking account.
    if ((!lock && !caller && !invoker) || (invoker && strcmp(invoker, user))) return PAM_IGNORE;
    struct passwd entry, *account = NULL;
    char buffer[4096];
    if (getpwnam_r(user, &entry, buffer, sizeof(buffer), &account) || !account ||
        account->pw_uid < 500 || account->pw_uid == (uid_t)-1 ||
        (caller && account->pw_uid != caller)) return PAM_IGNORE;
    FpRequest req = {.version = FP_VERSION, .action = lock ? FP_LOCK_VERIFY : FP_SUDO_VERIFY,
                     .uid = account->pw_uid, .value = lock_value};
    FpReply reply;
    Prompt prompt = {handle, flags};
    return fp_exchange(&req, lock ? NULL : hint, &prompt, &reply) == FP_SUCCESS && !reply.fid && !reply.gid &&
           !reply.value && !reply.name[0] ? PAM_SUCCESS : PAM_IGNORE;
}
PAM_EXTERN int pam_sm_setcred(pam_handle_t *handle, int flags, int argc, const char **argv) {
    (void)handle; (void)flags; (void)argc; (void)argv;
    return PAM_SUCCESS;
}
