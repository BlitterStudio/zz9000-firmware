/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef EHCI_VBUS_CYCLE_H
#define EHCI_VBUS_CYCLE_H

#include <stdint.h>

/* EHCI PORTSC current-connect-status bit. */
#define ZZUSB_PORTSC_CCS (1U << 0)

static inline int zzusb_vbus_cycle_needed(uint32_t portsc)
{
    return (portsc & ZZUSB_PORTSC_CCS) == 0U;
}

/*
 * ULPI Function Control for a host root port with nothing connected:
 * XcvrSelect = 01 (full speed), TermSelect = 1, OpMode = 00 (normal),
 * SuspendM = 1.  In HS mode (XcvrSelect = 00, TermSelect = 0) the PHY's
 * 45 ohm terminations swamp the pull-up of a device that is already
 * attached, and the controller never sees it connect.
 */
#define ZZUSB_ULPI_FC_XCVR_FS    (1U << 0)
#define ZZUSB_ULPI_FC_TERMSELECT (1U << 2)
#define ZZUSB_ULPI_FC_SUSPENDM   (1U << 6)
#define ZZUSB_ULPI_FC_IDLE \
    (ZZUSB_ULPI_FC_XCVR_FS | ZZUSB_ULPI_FC_TERMSELECT | ZZUSB_ULPI_FC_SUSPENDM)

/* The PHY belongs in its idle state whenever PORTSC shows no connection. */
static inline int zzusb_phy_idle_needed(uint32_t portsc)
{
    return (portsc & ZZUSB_PORTSC_CCS) == 0U;
}

#endif
