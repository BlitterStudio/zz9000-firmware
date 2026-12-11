// SPDX-License-Identifier: GPL-2.0+
/*
 * (C) Copyright 2014, Xilinx, Inc
 *
 * USB Low level initialization(Specific to zynq)
 *
 * ZZ9000 modifications (ULPI FS4LS XCVR mode for low-speed root-port
 * support, SICTRL / CONTROL register setup for ChipIdea TDI).
 *
 * Copyright (C) 2026 Dimitris Panokostas <midwan@gmail.com>
 */

#include "usb.h"
#include "ehci-ci.h"
#include "ulpi.h"
#include "ehci.h"
#include "ehci-vbus-cycle.h"
#include <stdio.h>
#include <xusbps_hw.h>
#include <sleep.h>

#define EINVAL 1

// see zynq TRM
#define USB_BASE_ADDR 0xE0002000

#define EHCI_ZYNQ_VBUS_OFF_US 100000U
#define EHCI_ZYNQ_VBUS_ON_US   20000U

int ehci_hcd_init(int index, enum usb_init_type init,
		struct ehci_hccr **hccr, struct ehci_hcor **hcor)
{
	if (index > 0) {
		printf("[ehci_hcd_init] index out of range: %d\n",index);
		return -EINVAL;
	}

	struct usb_ehci *ehci = (struct usb_ehci *)(USB_BASE_ADDR);

	if (hccr && hcor) {
		*hccr = (struct ehci_hccr *)((uint32_t)&ehci->caplength);
		*hcor = (struct ehci_hcor *)((uint32_t)*hccr + HC_LENGTH(ehci_readl(&(*hccr)->cr_capbase)));
	}

	return 0;
}

int ehci_zynq_probe(struct zynq_ehci_priv *priv)
{
	struct ehci_hccr *hccr;
	struct ehci_hcor *hcor;
	struct ulpi_viewport ulpi_vp;
	/* Used for writing the ULPI data address */
	struct ulpi_regs *ulpi = (struct ulpi_regs *)0;
	int ret;

	struct usb_ehci *ehci = (struct usb_ehci *)(USB_BASE_ADDR);
	priv->ehci = ehci;

	XUsbPs_ResetHw(USB_BASE_ADDR);

	hccr = (struct ehci_hccr *)((uint32_t)&priv->ehci->caplength);
	hcor = (struct ehci_hcor *)((uint32_t) hccr + HC_LENGTH(ehci_readl(&hccr->cr_capbase)));

	//printf("[ehci-zynq] hccr: %p hcor: %p\n", hccr, hcor);

	priv->ehcictrl.hccr = hccr;
	priv->ehcictrl.hcor = hcor;

	ulpi_vp.viewport_addr = (u32)&priv->ehci->ulpi_viewpoint;
	ulpi_vp.port_num = 0;

	//printf("[ehci-zynq] viewport_addr: %p\n", &priv->ehci->ulpi_viewpoint);
// lifted from https://elixir.bootlin.com/u-boot/latest/source/drivers/usb/host/ehci-fsl.c#L275
/* Set to Host mode + Stream Disable.
 *
 * SDIS (bit 4 on Zynq PS USB) disables the EHCI controller's
 * streaming/prefetch mode. Streaming mode expects AXI reads/writes
 * to keep up with the USB transfer rate; on a Zorro III card where
 * AXI is shared with the RTG graphics engine, AXI bandwidth drops
 * during frame updates and streaming reads hit qTD data-buffer
 * errors (status 0x20) on HS bulk IN — exactly what we saw on the
 * SanDisk USB stick. With SDIS set, the EHCI prefills its FIFO
 * fully before starting the transaction, trading a small amount of
 * throughput for reliability across the AXI bus.
 *
 * This is the standard Zynq / FSL / ChipIdea EHCI workaround;
 * Xilinx's XUsbPs driver also recommends SDIS for host mode.
 */
setbits_le32(&ehci->usbmode, CM_HOST | SDIS);

// Enable controller and select ULPI interface in CONTROL register
// bit 10: ULPI_SEL, bit 2: USB_EN
out_be32(&ehci->control, PHY_CLK_SEL_ULPI | USB_EN);

out_be32(&ehci->prictrl, 0x0000000c);
out_be32(&ehci->age_cnt_limit, 0x00000040);

/*
 * AXI burst-size tuning. EHCI DMA shares the AXI bus with the RTG
 * graphics engine; when graphics is busy, AXI arbitration can stall
 * small bursts and trigger EHCI Data Buffer Errors on HS bulk
 * transfers. Raising burst size amortises arbitration overhead:
 *   TXPBURST = 16 DWORDs (64 bytes per AXI burst)
 *   RXPBURST = 16 DWORDs (64 bytes per AXI burst)
 * This is the Xilinx-recommended default for Zynq PS USB; higher
 * values (32/64 DWORDs) may be explored if bulk throughput is still
 * contested by graphics.
 */
out_be32(&ehci->burstsize, 0x00001010);

// SICTRL bit 0 (SITP) should be 0 for ULPI
out_be32(&ehci->sictrl, 0);

// Select ULPI interface in PORTSC
clrsetbits_le32(&ehci->portsc, PORT_PTS_MSK, PORT_PTS_ULPI);

usleep(10000); /* delay required for PHY Clk to appear */

in_le32(&ehci->usbmode);

/* ULPI set flags */

ret = ulpi_init(&ulpi_vp);
if (ret) {
	puts("zynq ULPI viewport init failed\n");
	return -1;
}

// dp and dm pulldown = host mode
// extvbusind = vbus indicator input
ulpi_write(&ulpi_vp, &ulpi->otg_ctrl,
	   ULPI_OTG_DP_PULLDOWN | ULPI_OTG_DM_PULLDOWN |
	   ULPI_OTG_EXTVBUSIND);

/*
 * Start the ULPI PHY in its idle state for an unconnected host port:
 * full-speed transceiver with its termination (see
 * ehci_zynq_set_phy_idle below).
 *
 * Earlier revisions started in HS (XCVR_SELECT = 00, TERMSELECT = 0).
 * The 45 ohm HS terminations then hold both lines near ground against
 * the 1.5 k pull-up of a device that is already attached at power-on,
 * so PORTSC never reports the connect: a hub present at cold boot stayed
 * invisible until it was replugged (zz9000-firmware#194).
 *
 * The reset handler in usb_proxy still selects the mode a reset needs
 * (HS, or FS4LS for a low-speed device) and the wire speed afterwards;
 * it returns here when a reset finds nothing connected.
 */
ulpi_write(&ulpi_vp, &ulpi->function_ctrl,
	   ZZUSB_ULPI_FC_IDLE);

ulpi_write(&ulpi_vp, &ulpi->iface_ctrl, 0);

/* drive external vbus switch */
ulpi_write(&ulpi_vp, &ulpi->otg_ctrl_set,
	   ULPI_OTG_DRVVBUS | ULPI_OTG_DRVVBUS_EXT);

usleep(10000);


	// FIXME removing this made it work! probably because there is another ehci_reset in there?
	//return ehci_register(&priv->ehcictrl, hccr, hcor, NULL, 0, USB_INIT_HOST);
	return 0;
}

/*
 * A hub attached at cold boot can connect while the ChipIdea controller is
 * stopped, leaving PORTSC.CCS clear permanently.  Recreate its VBUS attach
 * only after ehci_common_init() has started the controller.
 */
int ehci_zynq_cycle_vbus_if_disconnected(
		struct ehci_ctrl *ctrl, struct ehci_zynq_vbus_cycle *cycle)
{
	struct usb_ehci *ehci = (struct usb_ehci *)USB_BASE_ADDR;
	struct ulpi_viewport ulpi_vp;
	struct ulpi_regs *ulpi = (struct ulpi_regs *)0;

	ulpi_vp.viewport_addr = (u32)&ehci->ulpi_viewpoint;
	ulpi_vp.port_num = 0;

	cycle->before_portsc = ehci_readl(&ctrl->hcor->or_portsc[0]);
	cycle->off_portsc = 0;
	cycle->on_portsc = 0;
	cycle->off_error = 0;
	cycle->on_error = 0;
	cycle->cycled = 0;
	if (!zzusb_vbus_cycle_needed(cycle->before_portsc)) {
		printf("[USB] boot VBUS: PORTSC=%08lx, cycle skipped\n",
		       (unsigned long)cycle->before_portsc);
		return 0;
	}

	cycle->cycled = 1;
	cycle->off_error = ulpi_write(&ulpi_vp, &ulpi->otg_ctrl_clear,
				      ULPI_OTG_DRVVBUS | ULPI_OTG_DRVVBUS_EXT);
	if (cycle->off_error)
		printf("[USB] boot VBUS off ULPI error: %d\n",
		       cycle->off_error);
	/* Let an attached hub recognize VBUS removal before restoring it. */
	usleep(EHCI_ZYNQ_VBUS_OFF_US);
	cycle->off_portsc = ehci_readl(&ctrl->hcor->or_portsc[0]);

	cycle->on_error = ulpi_write(&ulpi_vp, &ulpi->otg_ctrl_set,
				     ULPI_OTG_DRVVBUS | ULPI_OTG_DRVVBUS_EXT);
	if (cycle->on_error)
		printf("[USB] boot VBUS on ULPI error: %d\n", cycle->on_error);
	usleep(EHCI_ZYNQ_VBUS_ON_US);
	cycle->on_portsc = ehci_readl(&ctrl->hcor->or_portsc[0]);

	printf("[USB] boot VBUS: before=%08lx off=%08lx on=%08lx "
	       "errors=%d/%d\n", (unsigned long)cycle->before_portsc,
	       (unsigned long)cycle->off_portsc,
	       (unsigned long)cycle->on_portsc, cycle->off_error,
	       cycle->on_error);
	return cycle->off_error ? cycle->off_error : cycle->on_error;
}

/*
 * Runtime ULPI transceiver-select switch. The reset handler first
 * uses FS4LS while asserting root-port reset for FS/LS devices, then
 * selects the actual post-reset wire speed before the first packet.
 * LS devices time out if we leave the PHY in FS4LS for the data phase:
 * the EHCI QH says low-speed, but the ULPI transmitter remains in the
 * reset helper mode.
 */
static int ehci_zynq_set_phy_xcvr(unsigned xcvr)
{
	struct usb_ehci *ehci = (struct usb_ehci *)USB_BASE_ADDR;
	struct ulpi_viewport ulpi_vp;
	struct ulpi_regs *ulpi = (struct ulpi_regs *)0;

	ulpi_vp.viewport_addr = (u32)&ehci->ulpi_viewpoint;
	ulpi_vp.port_num = 0;

	return ulpi_write(&ulpi_vp, &ulpi->function_ctrl,
	                  xcvr | ULPI_FC_OPMODE_NORMAL | ULPI_FC_SUSPENDM);
}

/*
 * No device on the root port: full-speed transceiver and termination, the
 * state in which the 15 k pull-downs let a device pull-up show as J or K.
 */
int ehci_zynq_set_phy_idle(void)
{
	struct usb_ehci *ehci = (struct usb_ehci *)USB_BASE_ADDR;
	struct ulpi_viewport ulpi_vp;
	struct ulpi_regs *ulpi = (struct ulpi_regs *)0;

	ulpi_vp.viewport_addr = (u32)&ehci->ulpi_viewpoint;
	ulpi_vp.port_num = 0;

	return ulpi_write(&ulpi_vp, &ulpi->function_ctrl, ZZUSB_ULPI_FC_IDLE);
}

int ehci_zynq_set_phy_mode(int for_low_speed)
{
	return ehci_zynq_set_phy_xcvr(for_low_speed ?
				      ULPI_FC_FS4LS : ULPI_FC_HIGH_SPEED);
}

int ehci_zynq_set_phy_speed(enum usb_device_speed speed)
{
	switch (speed) {
	case USB_SPEED_LOW:
		return ehci_zynq_set_phy_xcvr(ULPI_FC_LOW_SPEED);
	case USB_SPEED_FULL:
		return ehci_zynq_set_phy_xcvr(ULPI_FC_FULL_SPEED);
	case USB_SPEED_HIGH:
	default:
		return ehci_zynq_set_phy_xcvr(ULPI_FC_HIGH_SPEED);
	}
}
