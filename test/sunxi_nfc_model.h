/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * TEST ONLY: what the A10/A20 NAND controller puts on the bus for one
 * NFC_REG_CMD write. Order: CMD1, address cycles, then for reads CMD2
 * (from RCMD_SET), wait for R/B, data in; for writes (NFC_ACCESS_DIR)
 * data out, CMD2 (from WCMD_SET), wait. This is the order sunxi_nand
 * relies on for page reads (00h addr 30h wait data) and page programs
 * (80h addr data 10h wait).
 */
#ifndef SUNXI_NFC_MODEL_H
#define SUNXI_NFC_MODEL_H

#include "hynix_model.h"

#define SNFC_ADR_NUM_MSK	(7u << 16)
#define SNFC_ADR_NUM(x)		(((x) - 1u) << 16)
#define SNFC_SEND_ADR		(1u << 19)
#define SNFC_ACCESS_DIR		(1u << 20)
#define SNFC_DATA_TRANS		(1u << 21)
#define SNFC_SEND_CMD1		(1u << 22)
#define SNFC_WAIT_FLAG		(1u << 23)
#define SNFC_SEND_CMD2		(1u << 24)
#define SNFC_DATA_SWAP_METHOD	(1u << 26)
#define SNFC_SRAM_SIZE		1024

void snfc_run(struct hm_chip *m, u32 cmd, u32 extcmd, const u32 *addrs,
	      u32 cnt, const u8 *out, u8 *in);

#endif
