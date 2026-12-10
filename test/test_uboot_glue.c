// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Test of uboot/nand_hynix_rr.c (the U-Boot side of P6) in userspace, on
 * top of the transcribed U-Boot code paths in uboot_env.c.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "uboot_env.h"
#include "testutil.h"

/* the vendor sequence (vendor :956-1075), WAITs where R/B# is checked */
static const struct { u8 type, byte; u16 len; } vendor[] = {
	{ HYNIX_RR_CY_CMD, 0xff, 0 }, { HYNIX_RR_CY_WAIT, 0, 0 },
	{ HYNIX_RR_CY_CMD, 0x36, 0 }, { HYNIX_RR_CY_ADDR, 0xff, 0 },
	{ HYNIX_RR_CY_DOUT, 0x40, 0 }, { HYNIX_RR_CY_ADDR, 0xcc, 0 },
	{ HYNIX_RR_CY_DOUT, 0x4d, 0 }, { HYNIX_RR_CY_CMD, 0x16, 0 },
	{ HYNIX_RR_CY_CMD, 0x17, 0 }, { HYNIX_RR_CY_CMD, 0x04, 0 },
	{ HYNIX_RR_CY_CMD, 0x19, 0 }, { HYNIX_RR_CY_CMD, 0x00, 0 },
	{ HYNIX_RR_CY_ADDR, 0x00, 0 }, { HYNIX_RR_CY_ADDR, 0x00, 0 },
	{ HYNIX_RR_CY_ADDR, 0x00, 0 }, { HYNIX_RR_CY_ADDR, 0x02, 0 },
	{ HYNIX_RR_CY_ADDR, 0x00, 0 }, { HYNIX_RR_CY_CMD, 0x30, 0 },
	{ HYNIX_RR_CY_WAIT, 0, 0 }, { HYNIX_RR_CY_DIN, 0, 2 },
	{ HYNIX_RR_CY_DIN, 0, 1024 },
	{ HYNIX_RR_CY_CMD, 0xff, 0 }, { HYNIX_RR_CY_WAIT, 0, 0 },
	{ HYNIX_RR_CY_CMD, 0x38, 0 }, { HYNIX_RR_CY_WAIT, 0, 0 },
};

static void test_enable_and_levels(void)
{
	unsigned int i, n = sizeof(vendor) / sizeof(vendor[0]);
	int l;

	ub_setup(true, true, ub_good_id, false);
	nand_hynix_h27ucg8t2atr_rr_init(&ub_chip);
	CHECK(ub_chip.setup_read_retry && ub_chip.read_retries == 8, "installed, 8 levels");
	CHECK(ub_model.violations == 0, "no violation (%s)", ub_model.last_violation);
	CHECK(hm_level(&ub_model, &ub_table) == 0, "level 0 after init");
	for (i = 0; i < n && i < ub_model.ncycles; i++)
		CHECK(ub_model.log[i].type == vendor[i].type &&
		      ub_model.log[i].byte == vendor[i].byte &&
		      ub_model.log[i].len == vendor[i].len,
		      "cycle %u: %u/%02x/%u, vendor %u/%02x/%u", i,
		      ub_model.log[i].type, ub_model.log[i].byte, ub_model.log[i].len,
		      vendor[i].type, vendor[i].byte, vendor[i].len);
	CHECK(ub_model.ncycles == n + 8 * 4, "OTP read + level 0: %u cycles",
	      ub_model.ncycles);

	for (l = 1; l < 8; l++) {
		CHECK(ub_chip.setup_read_retry(&ub_chip.mtd, l) == 0, "set level %d", l);
		CHECK(hm_level(&ub_model, &ub_table) == l, "chip at level %d", l);
	}
	CHECK(ub_chip.setup_read_retry(&ub_chip.mtd, 8) == -EINVAL, "level 8 refused");
	ub_chip.setup_read_retry(&ub_chip.mtd, 5);
	nand_hynix_rr_quiesce();
	CHECK(hm_level(&ub_model, &ub_table) == 0, "quiesce: level 0");
	CHECK(ub_model.violations == 0 && ub_model.program_erase == 0,
	      "clean bus (%s)", ub_model.last_violation);
	CHECK(ub_selects == 1, "quiesce selected the chip");

	/* the shared hook: no second write of the level the chip holds */
	i = ub_model.ncycles;
	CHECK(ub_chip.setup_read_retry(&ub_chip.mtd, 0) == 0 &&
	      ub_model.ncycles == i, "level 0 at level 0: nothing sent");
	CHECK(ub_chip.setup_read_retry(&ub_chip.mtd, 2) == 0 &&
	      ub_model.ncycles == i + 8 * 4 && hm_level(&ub_model, &ub_table) == 2,
	      "level 2 written");
	CHECK(ub_chip.setup_read_retry(&ub_chip.mtd, 2) == 0 &&
	      ub_model.ncycles == i + 8 * 4, "level 2 again: nothing sent");
	nand_hynix_rr_quiesce();
	CHECK(hm_level(&ub_model, &ub_table) == 0 &&
	      ub_model.ncycles == i + 8 * 4 + 2 + 8 * 4,
	      "quiesce: FFh and level 0 in full");
	CHECK(ub_model.violations == 0, "clean bus (%s)", ub_model.last_violation);
}

static void test_refusals(void)
{
	static const u8 other[8] = { 0xad, 0xde, 0x14, 0xa7, 0x42, 0x4a, 0, 0 };
	unsigned int i;

	ub_setup(true, true, ub_good_id, true);
	nand_hynix_h27ucg8t2atr_rr_init(&ub_chip);
	CHECK(!ub_chip.setup_read_retry && !ub_chip.read_retries, "bad OTP: not installed");
	CHECK(ub_model.otp_reads == 5 && ub_model.commits == 5,
	      "bad OTP: 5 attempts, no level written");
	i = ub_model.ncycles;
	nand_hynix_rr_quiesce();
	CHECK(ub_model.ncycles == i, "quiesce after a refusal sends nothing");

	ub_setup(true, true, other, false);
	nand_hynix_h27ucg8t2atr_rr_init(&ub_chip);
	CHECK(!ub_chip.setup_read_retry && ub_model.ncycles == 0,
	      "other chip: silent, nothing sent");

	ub_setup(true, false, ub_good_id, false);
	nand_hynix_h27ucg8t2atr_rr_init(&ub_chip);
	CHECK(!ub_chip.setup_read_retry && ub_model.ncycles == 0,
	      "no NAND_NEED_SCRAMBLING: nothing sent");

	ub_setup(true, true, ub_good_id, false);
	ub_chip.mtd.name = "H27UBG8T2BTR";
	nand_hynix_h27ucg8t2atr_rr_init(&ub_chip);
	CHECK(!ub_chip.setup_read_retry && ub_model.ncycles == 0,
	      "other model name: nothing sent");
}

static void test_no_rb(void)
{
	ub_setup(false, true, ub_good_id, false);
	nand_hynix_h27ucg8t2atr_rr_init(&ub_chip);
	CHECK(ub_chip.setup_read_retry, "no R/B#: installed");
	CHECK(ub_model.violations == 0, "no R/B#: clean (%s)", ub_model.last_violation);
	ub_chip.setup_read_retry(&ub_chip.mtd, 3);
	CHECK(hm_level(&ub_model, &ub_table) == 3, "no R/B#: level 3");
	nand_hynix_rr_quiesce();
	CHECK(hm_level(&ub_model, &ub_table) == 0, "no R/B#: quiesce");
}

/* Without the sunxi_nand.c part of P6 the address-only cycle (CCh) is
 * followed by a stale CMD2 and the OTP entry fails. */
static void test_unpatched_cmd_ctrl(void)
{
	ub_cmd_ctrl_patched = false;
	ub_setup(true, true, ub_good_id, false);
	nand_hynix_h27ucg8t2atr_rr_init(&ub_chip);
	CHECK(ub_model.violations > 0, "unpatched cmd_ctrl: protocol violation (%s)",
	      ub_model.last_violation);
	CHECK(!ub_chip.setup_read_retry, "unpatched cmd_ctrl: not installed");
	printf("  unpatched sunxi cmd_ctrl, first violation: %s\n",
	       ub_model.first_violation);
	ub_cmd_ctrl_patched = true;
}

int main(void)
{
	ub_quiet = true;	/* the glue's console messages are not checked */
	test_enable_and_levels();
	test_refusals();
	test_no_rb();
	test_unpatched_cmd_ctrl();
	return test_report("test_uboot_glue");
}
