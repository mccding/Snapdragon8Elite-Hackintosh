/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* piano-login-text-mount.c — Mount read-only bindfs union overlays for
 * loginwindow.bundle and loginwindow.app Resources so localized login/lock
 * captions can be customized without modifying the sealed system snapshot.
 * Requires com.apple.private.bindfs-allow.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define KILL_SWITCH "/private/var/db/piano-userland/login-text/off"

struct Overlay {
    const char *src;
    const char *dst;
    const char *marker;
};

static const struct Overlay kOverlays[] = {
    {
        "/private/var/piano/login-text/plugin",
        "/System/Library/CoreServices/SecurityAgentPlugins/loginwindow.bundle/Contents/Resources",
        "/private/var/piano/login-text/plugin/loginwindow.loctable",
    },
    {
        "/private/var/piano/login-text/app",
        "/System/Library/CoreServices/loginwindow.app/Contents/Resources",
        "/private/var/piano/login-text/app/loginwindow.loctable",
    },
};

static int mount_one(const struct Overlay *o) {
    struct stat st;
    if (stat(o->marker, &st) != 0) {
        fprintf(stderr, "piano-login-text-mount: missing %s (skipping)\n", o->marker);
        return 0;
    }
    struct statfs fs;
    if (statfs(o->dst, &fs) == 0 &&
        strcmp(fs.f_mntonname, o->dst) == 0 &&
        strcmp(fs.f_fstypename, "bindfs") == 0) {
        printf("piano-login-text-mount: already mounted %s\n", o->dst);
        return 0;
    }
    if (mount("bindfs", o->dst, MNT_RDONLY | MNT_UNION, (void *)o->src) != 0) {
        fprintf(stderr, "piano-login-text-mount: mount bindfs %s -> %s failed: %s (errno=%d)\n",
                o->src, o->dst, strerror(errno), errno);
        return 1;
    }
    printf("piano-login-text-mount: mounted %s -> %s\n", o->src, o->dst);
    return 0;
}

int main(void) {
    struct stat st;
    if (geteuid() != 0) {
        fprintf(stderr, "piano-login-text-mount: root required\n");
        return 1;
    }
    if (stat(KILL_SWITCH, &st) == 0) {
        puts("piano-login-text-mount: disabled by kill switch");
        return 0;
    }
    int rc = 0;
    for (size_t i = 0; i < sizeof(kOverlays) / sizeof(kOverlays[0]); ++i) {
        rc |= mount_one(&kOverlays[i]);
    }
    return rc;
}
