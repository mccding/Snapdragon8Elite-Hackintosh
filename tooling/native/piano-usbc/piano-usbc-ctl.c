/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* piano-usbc-ctl: read-only USB-C / DisplayPort / USB-Host status inspector for Xiaomi Pad 8 Pro.
 * Strictly read-only: queries IORegistry via /usr/sbin/ioreg (zero writes, zero sysctl mutations).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void run_ro(const char *title, const char *cmd)
{
    printf("=== %s ===\n", title);
    fflush(stdout);
    int rc = system(cmd);
    if (rc != 0)
        printf("(unavailable or inactive, rc=%d)\n", rc);
}

int main(int argc, char **argv)
{
    if (argc > 1 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        printf("Usage: piano-usbc-ctl [status]\n"
               "  Read-only USB-C / DisplayPort / USB-Host IORegistry telemetry dump.\n");
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "status") != 0) {
        fprintf(stderr, "piano-usbc-ctl: read-only utility; only 'status' is supported (got '%s')\n", argv[1]);
        return 2;
    }
    run_ro("PianoDp", "/usr/sbin/ioreg -r -n PianoDp -d 2 | /usr/bin/grep -iE 'piano-dp|PianoDp'");
    run_ro("PianoUsbHost", "/usr/sbin/ioreg -r -n PianoUsbHost -d 2 | /usr/bin/grep -iE 'piano-usb|qmp|role|uasp|PianoUsbHost'");
    run_ro("PianoPower USB-C", "/usr/sbin/ioreg -r -n PianoPower -d 2 | /usr/bin/grep -iE 'usbc|dp|dio|qmp|vbus|role|combo'");
    run_ro("USB Host Interfaces", "/usr/sbin/ioreg -r -c IOUSBHostInterface -d 1 | /usr/bin/grep -iE 'bInterfaceProtocol|Product|Speed|UASP'");
    return 0;
}
