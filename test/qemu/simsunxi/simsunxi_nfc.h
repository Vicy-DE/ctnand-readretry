/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * TEST ONLY: what simsunxi passes as platform data to the QEMU test build
 * of ctnand_rr (CTRR_TEST_NFC_EMU): register access to simsunxi's model of
 * the NAND controller registers, in place of the mapping of the real
 * controller that the shipped module makes. QEMU has no sunxi NAND
 * controller; this lets the module's emergency restore (SPEC §5.3) drive
 * the same chip model as the normal path, from the kernel's real restart
 * and panic paths.
 */
#ifndef SIMSUNXI_NFC_H
#define SIMSUNXI_NFC_H

#include "ctrr_pio.h"

struct simsunxi_nfc {
	const struct ctrr_pio_ops *ops;
	void *ctx;
	u32 cs;		/* chip select of the chip (DT "reg") */
	u32 rb;		/* R/B pin (DT "allwinner,rb") */
};

#endif
