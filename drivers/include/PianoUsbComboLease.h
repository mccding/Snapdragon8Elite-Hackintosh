/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Cross-kext QMP USB3/DP combo PHY lease & arbitration contract (SM8750).
 *
 * Sole runtime owner: PianoPower (L16), which sits below both PianoUsbHost (L25) and PianoDp (L29)
 * in the kext link graph. All state transitions are serialized by an IOLock inside PianoPower
 * (never an IOSimpleLock: I2C/MMIO/delays may sleep).
 */
#ifndef PIANO_USB_COMBO_LEASE_H
#define PIANO_USB_COMBO_LEASE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bit definitions in the shared 32-bit lease word (matches QmpComboArbiter.h & UsbHostPinDPolicy.h). */
enum {
    PIANO_QMP_LEASE_USB3_NORMAL    = 1u << 0,
    PIANO_QMP_LEASE_USB3_REVERSE   = 1u << 1,
    PIANO_QMP_LEASE_USB3_MASK      = (1u << 0) | (1u << 1),
    PIANO_QMP_LEASE_DP             = 1u << 2,
    PIANO_QMP_LEASE_USB2HOST       = 1u << 3,
    PIANO_QMP_LEASE_PIN_D          = 1u << 4,
    PIANO_QMP_LEASE_ORIENT_REVERSE = 1u << 5,
    PIANO_QMP_LEASE_COM_ACTIVE     = 1u << 6,
    PIANO_QMP_LEASE_COM_RESET_DONE = 1u << 7,
    PIANO_QMP_LEASE_COM_DP2        = 1u << 8,
    PIANO_QMP_LEASE_COM_USB3       = 1u << 9,
    PIANO_QMP_LEASE_HELD_DP        = 1u << 10,
    PIANO_QMP_LEASE_HELD_USB3      = 1u << 11,
};

enum {
    PIANO_QMP_ACTION_NONE              = 0,
    PIANO_QMP_ACTION_BRING_UP          = 1,
    PIANO_QMP_ACTION_ATTACH_PEER       = 2,
    PIANO_QMP_ACTION_UPGRADE_TO_PIN_D  = 3,
};

enum {
    PIANO_QMP_TEARDOWN_NONE            = 0,
    PIANO_QMP_TEARDOWN_DEPART_KEEP_COM = 1,
    PIANO_QMP_TEARDOWN_POWER_DOWN_COM  = 2,
};

typedef struct {
    uint8_t  admitted;
    uint8_t  com_action;       /* PIANO_QMP_ACTION_* */
    uint8_t  pulse_sw_reset;
    uint8_t  pulse_bcr;
    uint8_t  write_power_down;
    uint8_t  write_typec;
    uint8_t  write_mode;
    uint8_t  clear_dp_reset;
    uint8_t  clear_usb3_reset;
    uint8_t  keep_dp_reset;
    uint8_t  keep_usb3_reset;
    uint8_t  dio_enable;
    uint8_t  dio_select;
    uint8_t  refcount;
    uint32_t phy_mode;
    uint32_t typec_ctrl;
    uint32_t word_after;
} PianoQmpComboPlan;

typedef struct {
    uint8_t  ok;
    uint8_t  com_action;       /* PIANO_QMP_TEARDOWN_* */
    uint8_t  held;
    uint8_t  peer_active;
    uint8_t  dio_enable;
    uint8_t  dio_select;
    uint8_t  refcount;
    uint8_t  reserved;
    uint32_t word_after;
} PianoQmpComboExit;

/* Implemented in drivers/PianoPower/PianoPower.cpp, serialized by PianoPower's IOLock.
 * Returns 0 on admission/success, negative errno (-EBUSY / -EINVAL) on refusal. */
int      piano_qmp_combo_acquire_dp4(bool reversed, bool keep_usb2, PianoQmpComboPlan *out);
int      piano_qmp_combo_acquire_dp2(bool reversed, bool keep_usb2, PianoQmpComboPlan *out);
int      piano_qmp_combo_acquire_usb3(bool reversed, bool pin_d_route, PianoQmpComboPlan *out);
int      piano_qmp_combo_acquire_usb2host(void);

int      piano_qmp_combo_release_dp4(bool verified, PianoQmpComboExit *out);
int      piano_qmp_combo_release_dp2(bool verified, PianoQmpComboExit *out);
int      piano_qmp_combo_release_usb3(bool reversed, bool verified, PianoQmpComboExit *out);
void     piano_qmp_combo_release_usb2host(void);

void     piano_qmp_combo_mark_reset_done(void);
uint32_t piano_qmp_combo_word(void);
bool     piano_qmp_combo_dp_active(void);

#ifdef __cplusplus
}
#endif

#endif /* PIANO_USB_COMBO_LEASE_H */
