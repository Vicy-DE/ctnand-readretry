// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The environment of Allwinner's boot0 NAND code (sunxi-nand-v12,
 * lib/src/boot0/) in userspace: a mock of the A10/A20 NAND flash controller
 * behind the register accessors of vendor_shim.h, the OSAL functions, and
 * the page read NFC_Read().
 *
 * Mock NFC. Register file and the 1 KiB SRAM RAM0 (+ RAM1). A write to
 * NFC_REG_CMD executes the command at once and sets NFC_CMD_INT_FLAG in
 * NFC_REG_ST, which the vendor's _wait_cmd_finish() polls and clears (write
 * 1 to clear). The command word is turned into bus cycles following the
 * controller's documented order (A10/A20 user manual, NFC_CMD register;
 * the same order mainline sunxi_nand relies on):
 *
 *   SEND_CMD1           CMD   <bits 7:0>
 *   SEND_ADR            ADR_NUM+1 x ADDR, bytes of ADDR_LOW then ADDR_HIGH
 *   ACCESS_DIR = 1      DATA_TRANS: NFC_REG_CNT x DOUT from RAM0
 *                       SEND_CMD2: CMD <WCMD_SET 7:0>;  WAIT_FLAG: WAIT
 *   ACCESS_DIR = 0      SEND_CMD2: CMD <RCMD_SET 7:0>;  WAIT_FLAG: WAIT
 *                       DATA_TRANS: DIN NFC_REG_CNT bytes into RAM0
 *
 * Page/batch commands (NFC_CMD_TYPE != 0), CMD3/CMD4, row auto-increment
 * and DMA are not modelled; the code under test does not use them, and the
 * mock aborts if it is asked to. R/B# always reads ready; the command FIFO
 * is never full.
 *
 * NFC_Read() replaces the vendor's (renamed at compile time, see Makefile):
 * that function is the ECC/DMA page read of the controller driver, not part
 * of read-retry, and both sides use the same eq_page_read() instead.
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "eq_common.h"
#include "nand_type.h"	/* nfc.h and the OSAL came with vendor_shim.h */

#define VNFC_REG_SPAN	0x100u
#define VNFC_RAM_FIRST	NFC_RAM0_BASE
#define VNFC_RAM_END	(NFC_RAM1_BASE + 0x400u)

static __u32 vreg[VNFC_REG_SPAN / 4];
static __u8 vram[VNFC_RAM_END - VNFC_RAM_FIRST];

static void __attribute__((noreturn)) vfatal(const char *what, unsigned long v)
{
	fflush(stdout);
	fprintf(stderr, "vendor_env: %s (0x%lx)\n", what, v);
	abort();
}

/* --- command execution ------------------------------------------------------- */

static void vnfc_exec(__u32 cmd)
{
	struct hynix_rr_cycle cy[16];
	unsigned long long addr;
	__u32 cnt = vreg[NFC_REG_o_CNT / 4];
	unsigned int n = 0, i, naddr;
	bool din = false;

	if (cmd & (__u32)NFC_CMD_TYPE)
		vfatal("page or batch command, not used by read-retry", cmd);
	if (cmd & (NFC_SEND_CMD3 | NFC_SEND_CMD4 | NFC_ROW_AUTO_INC))
		vfatal("CMD3/CMD4/row auto-increment not modelled", cmd);
	if ((cmd & NFC_DATA_TRANS) && (cnt == 0 || cnt > 1024))
		vfatal("data count out of range", cnt);

	addr = vreg[NFC_REG_o_ADDR_LOW / 4] |
	       (unsigned long long)vreg[NFC_REG_o_ADDR_HIGH / 4] << 32;

	if (cmd & NFC_SEND_CMD1)
		cy[n++] = (struct hynix_rr_cycle){ HYNIX_RR_CY_CMD, cmd & 0xff, 0 };
	if (cmd & NFC_SEND_ADR) {
		naddr = ((cmd & NFC_ADR_NUM) >> 16) + 1;
		for (i = 0; i < naddr; i++)
			cy[n++] = (struct hynix_rr_cycle){
				HYNIX_RR_CY_ADDR, (addr >> (8 * i)) & 0xff, 0 };
	}
	if (cmd & NFC_ACCESS_DIR) {
		if ((cmd & NFC_DATA_TRANS) && cnt > 8)
			vfatal("data-out longer than modelled", cnt);
		if (cmd & NFC_DATA_TRANS)
			for (i = 0; i < cnt; i++)
				cy[n++] = (struct hynix_rr_cycle){
					HYNIX_RR_CY_DOUT, vram[i], 0 };
		if (cmd & NFC_SEND_CMD2)
			cy[n++] = (struct hynix_rr_cycle){ HYNIX_RR_CY_CMD,
				vreg[NFC_REG_o_WCMD_SET / 4] & 0xff, 0 };
		if (cmd & NFC_WAIT_FLAG)
			cy[n++] = (struct hynix_rr_cycle){ HYNIX_RR_CY_WAIT, 0, 0 };
	} else {
		if (cmd & NFC_SEND_CMD2)
			cy[n++] = (struct hynix_rr_cycle){ HYNIX_RR_CY_CMD,
				vreg[NFC_REG_o_RCMD_SET / 4] & 0xff, 0 };
		if (cmd & NFC_WAIT_FLAG)
			cy[n++] = (struct hynix_rr_cycle){ HYNIX_RR_CY_WAIT, 0, 0 };
		if (cmd & NFC_DATA_TRANS) {
			cy[n++] = (struct hynix_rr_cycle){ HYNIX_RR_CY_DIN, 0,
							   (uint16_t)cnt };
			din = true;
		}
	}
	(void)din;

	/* a failing transaction: nothing on the bus, no completion flag */
	if (eq_fault_take(cy, (int)n))
		return;

	for (i = 0; i < n; i++)
		eq_bus_cycle(&cy[i], cy[i].type == HYNIX_RR_CY_DIN ? vram : NULL);
	vreg[NFC_REG_o_ST / 4] |= NFC_CMD_INT_FLAG;
}

/* --- register and SRAM accessors (vendor_shim.h) ----------------------------- */

__u32 vnfc_reg_read(__u32 off)
{
	if (off >= VNFC_REG_SPAN || off % 4)
		vfatal("register read outside the register file", off);
	if (off == NFC_REG_o_ST)	/* ready, FIFO empty */
		return (vreg[off / 4] | NFC_RB_STATE0) & ~NFC_CMD_FIFO_STATUS;
	return vreg[off / 4];
}

void vnfc_reg_write(__u32 off, __u32 val)
{
	if (off >= VNFC_REG_SPAN || off % 4)
		vfatal("register write outside the register file", off);
	switch (off) {
	case NFC_REG_o_ST:	/* interrupt flags: write 1 to clear */
		vreg[off / 4] &= ~(val & (NFC_RB_B2R | NFC_CMD_INT_FLAG |
					   NFC_DMA_INT_FLAG));
		break;
	case NFC_REG_o_CTL:	/* the controller reset completes at once */
		vreg[off / 4] = val & ~(__u32)NFC_RESET;
		break;
	case NFC_REG_o_CMD:
		vreg[off / 4] = val;
		vnfc_exec(val);
		break;
	default:
		vreg[off / 4] = val;
		break;
	}
}

__u32 vnfc_ram_read(__u32 off, unsigned int width)
{
	__u32 v = 0;
	unsigned int i;

	if (off < VNFC_RAM_FIRST || off + width > VNFC_RAM_END)
		vfatal("SRAM read out of range", off);
	for (i = 0; i < width; i++)
		v |= (__u32)vram[off - VNFC_RAM_FIRST + i] << (8 * i);
	return v;
}

void vnfc_ram_write(__u32 off, __u32 val, unsigned int width)
{
	unsigned int i;

	if (off < VNFC_RAM_FIRST || off + width > VNFC_RAM_END)
		vfatal("SRAM write out of range", off);
	for (i = 0; i < width; i++)
		vram[off - VNFC_RAM_FIRST + i] = (val >> (8 * i)) & 0xff;
}

/* --- the page read (replaces the vendor's NFC_Read) -------------------------- */

extern __u32 pagesize;	/* nfc_for_boot0.c, set by NFC_ChangMode() */

/*
 * @rcmd: 00h + 5 address cycles, then 05h, E0h, 30h (VS:164-173).
 * read_mode 1 is boot0's 1 KiB read of blocks 8..11; 0 an ordinary page.
 */
__s32 NFC_Read(NFC_CMD_LIST *rcmd, void *mainbuf, void *sparebuf,
	       __u8 read_mode, __u8 page_mode)
{
	const __u8 *a = rcmd->addr;
	__u32 col = a[0] | a[1] << 8;
	__u32 row = a[2] | a[3] << 8 | (__u32)a[4] << 16;
	__u32 len = read_mode == 1 ? 1024 : pagesize;
	bool ok;

	(void)page_mode;
	if (rcmd->value != 0x00 || rcmd->addr_cycle != 5 || len > EQ_PAGE_BYTES)
		vfatal("unexpected page read", rcmd->value);
	ok = eq_page_read(row, col, len, mainbuf);
	if (read_mode == 1) {
		eq_probe_result(row, mainbuf, sparebuf);
		return 0;
	}
	memset(sparebuf, 0xff, 4 * (len / 1024));
	return ok ? 0 : -ERR_ECC;
}

/* --- OSAL (lib/osal/nand_osal.h) -------------------------------------------- */

int NAND_Print(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	size_t n;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	n = strlen(buf);
	while (n && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	printf("# vendor-log %s\n", buf);
	return 0;
}

void *NAND_Malloc(unsigned int size)
{
	return calloc(1, size);
}

void NAND_Free(void *p, unsigned int size)
{
	(void)size;
	free(p);
}

void *NAND_Memcpy(void *dst, const void *src, unsigned int len)
{
	return memcpy(dst, src, len);
}

void *NAND_Memset(void *dst, int c, unsigned int len)
{
	return memset(dst, c, len);
}

/* NFC_Exit() (from PHY_Exit()) releases these: nothing to do */
void NAND_ClkDisable(void) { }
void NAND_ClkRelease(void) { }
void NAND_AHBDisable(void) { }
void NAND_PIORelease(void) { }
int NAND_ReleaseDMA(void) { return 0; }

/*
 * Only NFC_Init() and the replaced DMA page read use these, and neither runs
 * here; the 64-bit pointer casts in those paths (V:159, V:251, V:724) are
 * therefore never executed.
 */
static void __attribute__((noreturn)) not_reached(const char *name)
{
	vfatal(name, 0);
}

void *NAND_IORemap(unsigned int base, unsigned int size)
{
	(void)base, (void)size;
	not_reached("NAND_IORemap");
}

int NAND_ClkRequest(void) { not_reached("NAND_ClkRequest"); }
int NAND_AHBEnable(void) { not_reached("NAND_AHBEnable"); }
int NAND_ClkEnable(void) { not_reached("NAND_ClkEnable"); }
void *NAND_RequestDMA(void) { not_reached("NAND_RequestDMA"); }
void NAND_PIORequest(void) { not_reached("NAND_PIORequest"); }
int NAND_QueryDmaStat(void) { not_reached("NAND_QueryDmaStat"); }
int NAND_WaitDmaFinish(void) { not_reached("NAND_WaitDmaFinish"); }

int NAND_SetClk(unsigned int clk)
{
	(void)clk;
	not_reached("NAND_SetClk");
}

void NAND_DMAConfigStart(int rw, unsigned int addr, int len)
{
	(void)rw, (void)addr, (void)len;
	not_reached("NAND_DMAConfigStart");
}
