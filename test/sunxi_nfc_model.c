// SPDX-License-Identifier: GPL-2.0-or-later
/* TEST ONLY: NFC command word to bus cycles, see sunxi_nfc_model.h */
#include "sunxi_nfc_model.h"

static void bus(struct hm_chip *m, u8 type, u8 byte, u16 len, u8 *din)
{
	struct hynix_rr_cycle cy = { .type = type, .byte = byte, .len = len };

	hm_cycle(m, &cy, din);
}

void snfc_run(struct hm_chip *m, u32 cmd, u32 extcmd, const u32 *addrs,
	      u32 cnt, const u8 *out, u8 *in)
{
	unsigned int i, naddr;

	if (cmd & SNFC_SEND_CMD1)
		bus(m, HYNIX_RR_CY_CMD, cmd & 0xff, 0, 0);
	if (cmd & SNFC_SEND_ADR) {
		naddr = ((cmd & SNFC_ADR_NUM_MSK) >> 16) + 1;
		for (i = 0; i < naddr; i++)
			bus(m, HYNIX_RR_CY_ADDR,
			    (addrs[i / 4] >> ((i % 4) * 8)) & 0xff, 0, 0);
	}
	if (cmd & SNFC_ACCESS_DIR) {
		if (cmd & SNFC_DATA_TRANS)
			for (i = 0; i < cnt; i++)
				bus(m, HYNIX_RR_CY_DOUT, out[i], 0, 0);
		if (cmd & SNFC_SEND_CMD2)
			bus(m, HYNIX_RR_CY_CMD, extcmd & 0xff, 0, 0);
		if (cmd & SNFC_WAIT_FLAG)
			bus(m, HYNIX_RR_CY_WAIT, 0, 0, 0);
	} else {
		if (cmd & SNFC_SEND_CMD2)
			bus(m, HYNIX_RR_CY_CMD, extcmd & 0xff, 0, 0);
		if (cmd & SNFC_WAIT_FLAG)
			bus(m, HYNIX_RR_CY_WAIT, 0, 0, 0);
		if (cmd & SNFC_DATA_TRANS)
			bus(m, HYNIX_RR_CY_DIN, 0, (u16)cnt, in);
	}
}
