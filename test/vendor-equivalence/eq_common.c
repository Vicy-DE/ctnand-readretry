// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Vendor-equivalence test: scenarios, chip set-up, bus layer, page read and
 * the acceptance-rule oracles shared by vendor_trace and new_trace. See
 * eq_common.h and README.md.
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "eq_common.h"

struct eq_state eq;

/* --- scenarios -------------------------------------------------------------- */

#define INIT		{ .kind = EQ_INIT }
#define SET(l)		{ .kind = EQ_SET, .arg = (l) }
#define SET_FAIL(l, n)	{ .kind = EQ_SET, .arg = (l), .fault_cmd16 = (n) }
#define INIT_FAIL(n)	{ .kind = EQ_INIT, .fault_cmd16 = (n) }
#define INIT_FAIL_ALL	{ .kind = EQ_INIT, .fault_cmd16 = EQ_FAULT_EVERY }
#define READ(r, m)	{ .kind = EQ_READ, .row = (r), .mask = (m) }
#define EXIT		{ .kind = EQ_EXIT }
#define LEVELS_1_7_0	SET(1), SET(2), SET(3), SET(4), SET(5), SET(6), SET(7), SET(0)

/* two ordinary pages (block 0x123, pages 0x45 and 0x46) */
#define ROW_A		0x12345
#define ROW_B		0x12346

/* the U-Boot glue has no failing bus operation: legacy cmd_ctrl/read_buf */
#define NO_UBOOT_FAULT	"the U-Boot glue's bus operations cannot fail"

#define VALUES(id_, tbl_, title_)					\
	{ .id = id_, .title = title_, .table = tbl_, .otp = OTP_GOOD,	\
	  .steps = { INIT, LEVELS_1_7_0 } }

const struct eq_scenario eq_scenarios[] = {
	/* A: the OTP table at init */
	{ .id = "A1", .title = "OTP read, good table", .otp = OTP_GOOD,
	  .steps = { INIT } },
	{ .id = "A2", .title = "OTP read, copy 0 corrupted (7 intact)",
	  .otp = OTP_BAD_COPY0, .steps = { INIT } },
	{ .id = "A3", .title = "OTP read, reads 1-2 corrupted, read 3 good",
	  .otp = OTP_TRANSIENT2, .steps = { INIT } },
	{ .id = "A4", .title = "OTP read, all copies bad on every read; exit",
	  .otp = OTP_ALL_BAD, .steps = { INIT, EXIT } },
	{ .id = "A5", .title = "OTP read, only copy 3 intact; exit",
	  .otp = OTP_SINGLE_INTACT, .steps = { INIT, EXIT } },
	{ .id = "A6", .title = "OTP read, 2 intact copies that differ",
	  .otp = OTP_COPIES_DIFFER, .steps = { INIT } },
	{ .id = "A7", .title = "OTP read, flat table (8 equal levels)",
	  .otp = OTP_FLAT, .steps = { INIT } },
	{ .id = "A8", .title = "OTP read, header 08 07, copies intact",
	  .otp = OTP_BAD_HEADER, .steps = { INIT } },
	{ .id = "A9", .title = "boot0 entry, no saved table in blocks 8-11",
	  .otp = OTP_GOOD, .entry = EQ_ENTRY_BOOT0, .steps = { INIT } },
	{ .id = "A10", .title = "boot0 entry, saved table in block 9",
	  .otp = OTP_GOOD, .entry = EQ_ENTRY_BOOT0, .saved_block = 9,
	  .steps = { INIT } },
	{ .id = "A11", .title = "all copies bad; page that needs level 2",
	  .otp = OTP_ALL_BAD, .steps = { INIT, READ(ROW_A, 0xfc) } },
	{ .id = "A12", .title = "OTP read, entry 16h times out once (transient)",
	  .uboot_na = NO_UBOOT_FAULT, .steps = { INIT_FAIL(1) } },
	{ .id = "A13", .title = "OTP read, every 16h times out; exit",
	  .uboot_na = NO_UBOOT_FAULT, .steps = { INIT_FAIL_ALL, EXIT } },

	/* B: setting levels */
	{ .id = "B1", .title = "set levels 1..7, then 0",
	  .steps = { INIT, LEVELS_1_7_0 } },
	{ .id = "B2", .title = "set level 3 twice",
	  .steps = { INIT, SET(3), SET(3) } },
	{ .id = "B3", .title = "level 2 write fails at its 2nd 16h, then level 3",
	  .uboot_na = NO_UBOOT_FAULT,
	  .steps = { INIT, SET_FAIL(2, 2), SET(3) } },
	{ .id = "B4", .title = "level 2 write fails at its 2nd 16h, then exit",
	  .uboot_na = NO_UBOOT_FAULT,
	  .steps = { INIT, SET_FAIL(2, 2), EXIT } },

	/* C: read-retry during a page read */
	{ .id = "C0", .title = "page clean at level 0",
	  .steps = { INIT, READ(ROW_A, 0xff) } },
	{ .id = "C1", .title = "page recovers at level 1",
	  .steps = { INIT, READ(ROW_A, 0xfe) } },
	{ .id = "C2", .title = "page recovers at level 2",
	  .steps = { INIT, READ(ROW_A, 0xfc) } },
	{ .id = "C3", .title = "page recovers at level 3",
	  .steps = { INIT, READ(ROW_A, 0xf8) } },
	{ .id = "C7", .title = "page recovers at level 7",
	  .steps = { INIT, READ(ROW_A, 0x80) } },
	{ .id = "C8", .title = "page never recovers",
	  .steps = { INIT, READ(ROW_A, 0x00) } },
	{ .id = "C9", .title = "page A recovers at 3, then clean page B",
	  .steps = { INIT, READ(ROW_A, 0xf8), READ(ROW_B, 0xff) } },
	{ .id = "C10", .title = "page A recovers at 3, page B at 5",
	  .steps = { INIT, READ(ROW_A, 0xf8), READ(ROW_B, 0xe0) } },
	{ .id = "C11", .title = "page A recovers at 3, page B only at 1",
	  .steps = { INIT, READ(ROW_A, 0xf8), READ(ROW_B, 0x02) } },

	/* D: restoring the defaults at exit */
	{ .id = "D1", .title = "exit at level 0",
	  .steps = { INIT, EXIT } },
	{ .id = "D2", .title = "exit after a page that never recovered",
	  .steps = { INIT, READ(ROW_A, 0x00), EXIT } },

	/* E: register values, 8 levels x 8 registers, several tables */
	VALUES("E1", TBL_EXAMPLE, "values, example table"),
	VALUES("E2", TBL_EDGES, "values, only 00 7f 80 ff 01 7e 81 fe"),
	VALUES("E3", TBL_NEGATIVE, "values, levels = level 0 - 6L (wrapping)"),
	VALUES("E4", TBL_SIGN, "values, rows crossing 7f/80 and ff/00"),
	VALUES("E5", TBL_RANDOM1, "values, random table 1"),
	VALUES("E6", TBL_RANDOM2, "values, random table 2"),
	VALUES("E7", TBL_RANDOM3, "values, random table 3"),
	VALUES("E8", TBL_RANDOM4, "values, random table 4"),
};

const unsigned int eq_nscenarios = sizeof(eq_scenarios) / sizeof(eq_scenarios[0]);

/* --- tables and OTP images ------------------------------------------------ */

static uint32_t xorshift32(uint32_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 17;
	*s ^= *s << 5;
	return *s;
}

void eq_build_table(unsigned int kind, struct hynix_rr_table *t)
{
	static const uint8_t edge[8] = {
		0x00, 0x7f, 0x80, 0xff, 0x01, 0x7e, 0x81, 0xfe
	};
	static const uint8_t base[8] = {
		0x00, 0x05, 0x10, 0x7f, 0x80, 0xff, 0x03, 0x40
	};
	unsigned int l, r;
	uint32_t s;

	for (l = 0; l < HYNIX_RR_LEVELS; l++)
		for (r = 0; r < HYNIX_RR_REGS; r++)
			t->val[l][r] = 0;

	switch (kind) {
	case TBL_EXAMPLE:
		hm_example_table(t, 0x58);
		break;
	case TBL_EDGES:
		for (l = 0; l < HYNIX_RR_LEVELS; l++)
			for (r = 0; r < HYNIX_RR_REGS; r++)
				t->val[l][r] = edge[(r + l) % 8];
		break;
	case TBL_NEGATIVE:
		for (l = 0; l < HYNIX_RR_LEVELS; l++)
			for (r = 0; r < HYNIX_RR_REGS; r++)
				t->val[l][r] = (uint8_t)(base[r] - 6 * l);
		break;
	case TBL_SIGN:
		for (l = 0; l < HYNIX_RR_LEVELS; l++)
			for (r = 0; r < HYNIX_RR_REGS; r++)
				t->val[l][r] = (uint8_t)((r % 2 ? 0xff : 0x7f) +
					((int)l - 3) * (int)(r / 2 + 1));
		break;
	default:	/* TBL_RANDOMn */
		s = 0x9e3779b9u * (kind - TBL_RANDOM1 + 1);
		for (l = 0; l < HYNIX_RR_LEVELS; l++)
			for (r = 0; r < HYNIX_RR_REGS; r++)
				t->val[l][r] = (uint8_t)(xorshift32(&s) >> 24);
		break;
	}
}

/* the table the chip holds: the scenario's, flattened for OTP_FLAT */
static void chip_table(const struct eq_scenario *sc, struct hynix_rr_table *t)
{
	unsigned int l;

	eq_build_table(sc->table, t);
	if (sc->otp == OTP_FLAT)
		for (l = 1; l < HYNIX_RR_LEVELS; l++)
			memcpy(t->val[l], t->val[0], HYNIX_RR_REGS);
}

/* byte i (0..63 value, 64..127 inverse) of copy j in the 1026-byte image */
#define CP(img, j, i)	((img)[HYNIX_RR_HDR_BYTES + (j) * HYNIX_RR_COPY_BYTES + (i)])

void eq_otp_image(const struct eq_scenario *sc, unsigned int attempt,
		  uint8_t *img)
{
	struct hynix_rr_table t;
	unsigned int j;

	chip_table(sc, &t);
	hm_make_otp(img, &t);
	switch (sc->otp) {
	case OTP_BAD_COPY0:
		CP(img, 0, 10) ^= 0x04;
		break;
	case OTP_ALL_BAD:
		for (j = 0; j < HYNIX_RR_COPIES; j++)
			CP(img, j, 64 + 6) ^= 0x01;
		break;
	case OTP_TRANSIENT2:
		if (attempt <= 2)
			for (j = 0; j < HYNIX_RR_COPIES; j++)
				CP(img, j, 3) ^= 0x08;
		break;
	case OTP_SINGLE_INTACT:
		for (j = 0; j < HYNIX_RR_COPIES; j++)
			if (j != 3)
				CP(img, j, 64 + 20) ^= 0x40;
		break;
	case OTP_COPIES_DIFFER:
		CP(img, 0, 2) ^= 0x10;			/* level 0, register AA */
		CP(img, 0, 64 + 2) = (uint8_t)~CP(img, 0, 2);
		for (j = 2; j < HYNIX_RR_COPIES; j++)
			CP(img, j, 64 + 20) ^= 0x40;
		break;
	case OTP_BAD_HEADER:
		img[1] = 0x07;
		break;
	default:
		break;
	}
}

/*
 * V's acceptance of one OTP read (_vender_get_param_otp_hynix(), V:1031-1063):
 * the header must be 08 08, and the first copy whose 64 bytes each sum to
 * FFh with their inverse is taken. Returns that copy or -1.
 */
int eq_rule_vendor(const uint8_t *img, const char **why)
{
	unsigned int i, j;

	for (j = 0; j < HYNIX_RR_COPIES; j++) {
		for (i = 0; i < HYNIX_RR_SET_BYTES; i++)
			if ((int)CP(img, j, i) + (int)CP(img, j, 64 + i) != 0xff)
				break;
		if (i == HYNIX_RR_SET_BYTES)
			break;
	}
	if (img[0] != 0x08 || img[1] != 0x08) {
		*why = "header";
		return -1;
	}
	if (j == HYNIX_RR_COPIES) {
		*why = "no-intact-copy";
		return -1;
	}
	*why = "";
	return (int)j;
}

/* SPEC §4, rules 1-6, written from the text of SPEC.md */
int eq_rule_spec(const uint8_t *img, const char **why)
{
	int intact[HYNIX_RR_COPIES], n = 0, first = -1;
	unsigned int i, j, l;

	for (j = 0; j < HYNIX_RR_COPIES; j++) {
		for (i = 0; i < HYNIX_RR_SET_BYTES; i++)
			if ((uint8_t)(CP(img, j, i) ^ CP(img, j, 64 + i)) != 0xff)
				break;
		intact[j] = i == HYNIX_RR_SET_BYTES;
		if (intact[j]) {
			n++;
			if (first < 0)
				first = (int)j;
		}
	}
	if (img[0] != 0x08 || img[1] != 0x08) {
		*why = "header";
		return -1;
	}
	if (n < 2) {
		*why = "fewer-than-2-intact-copies";
		return -1;
	}
	for (j = 0; j < HYNIX_RR_COPIES; j++)
		if (intact[j] && memcmp(&CP(img, j, 0), &CP(img, first, 0),
					HYNIX_RR_SET_BYTES)) {
			*why = "intact-copies-differ";
			return -1;
		}
	for (l = 1; l < HYNIX_RR_LEVELS; l++)
		if (memcmp(&CP(img, first, 0), &CP(img, first, 8 * l), 8))
			break;
	if (l == HYNIX_RR_LEVELS) {
		*why = "flat";
		return -1;
	}
	*why = "";
	return first;
}

/* --- scenario run --------------------------------------------------------- */

void eq_note(const char *fmt, ...)
{
	va_list ap;

	fputs("# note ", stdout);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
}

void eq_begin(const struct eq_scenario *sc, struct hm_chip *chip,
	      eq_chip_fn chip_cycle)
{
	uint8_t img[EQ_RAW_BYTES];
	unsigned int l, r;

	memset(&eq, 0, sizeof(eq));
	eq.sc = sc;
	eq.chip = chip;
	eq.chip_cycle = chip_cycle;
	chip_table(sc, &eq.table);
	eq_otp_image(sc, 1, img);
	hm_init(chip, img, eq.table.val[0]);	/* power-on: level 0 */

	printf("== %s | %s\n", sc->id, sc->title);
	for (l = 0; l < HYNIX_RR_LEVELS; l++) {
		printf("# meta table %u", l);
		for (r = 0; r < HYNIX_RR_REGS; r++)
			printf(" %02x", eq.table.val[l][r]);
		putchar('\n');
	}
}

void eq_step(unsigned int idx)
{
	const struct eq_step *st = &eq.sc->steps[idx];
	uint8_t img[EQ_RAW_BYTES];
	const char *wv, *ws;
	unsigned int a;
	int cv, cs;

	eq.step = st;
	eq.cmd16_seen = 0;
	switch (st->kind) {
	case EQ_INIT:
		printf("# step %u init\n", idx);
		for (a = 1; a <= HYNIX_RR_OTP_ATTEMPTS; a++) {
			eq_otp_image(eq.sc, a, img);
			cv = eq_rule_vendor(img, &wv);
			cs = eq_rule_spec(img, &ws);
			printf("# meta otp-attempt %u vendor=%s%d%s spec=%s%d%s\n",
			       a, cv < 0 ? "refuse:" : "accept:", cv < 0 ? 0 : cv,
			       wv, cs < 0 ? "refuse:" : "accept:", cs < 0 ? 0 : cs,
			       ws);
		}
		if (eq.sc->entry == EQ_ENTRY_BOOT0)
			printf("# meta boot0-entry saved-block %u\n",
			       eq.sc->saved_block);
		if (st->fault_cmd16 == EQ_FAULT_EVERY)
			printf("# meta fault c16 every\n");
		else if (st->fault_cmd16)
			printf("# meta fault c16 %d\n", st->fault_cmd16);
		break;
	case EQ_SET:
		printf("# step %u set %d\n", idx, st->arg);
		if (st->fault_cmd16)
			printf("# meta fault c16 %d\n", st->fault_cmd16);
		break;
	case EQ_READ:
		printf("# step %u read 0x%05x\n", idx, st->row);
		printf("# meta page 0x%05x mask 0x%02x\n", st->row, st->mask);
		break;
	case EQ_EXIT:
		printf("# step %u exit\n", idx);
		break;
	}
}

void eq_end(void)
{
	const struct hm_chip *c = eq.chip;

	printf("-- %lu cycles, violations %u, program/erase %u%s%s\n\n",
	       eq.ncycles, c->violations, c->program_erase,
	       c->violations ? ", first: " : "", c->first_violation);
	fflush(stdout);
}

/* --- bus ------------------------------------------------------------------ */

int eq_bus_cycle(const struct hynix_rr_cycle *cy, uint8_t *din)
{
	struct hm_chip *c = eq.chip;
	bool otp_data = cy->type == HYNIX_RR_CY_DIN && c->st == HM_DATA_OUT &&
			c->data_is_otp;
	unsigned int col0 = c->col, attempt = c->otp_reads, i;
	char line[HM_CYCLE_STR_MAX];
	uint8_t img[EQ_RAW_BYTES];
	int ret;

	hm_cycle_str(cy, line, sizeof(line));
	puts(line);
	eq.ncycles++;
	ret = eq.chip_cycle(c, cy, din);

	/* the OTP data of this read attempt (read noise of OTP_TRANSIENT2) */
	if (otp_data && din) {
		eq_otp_image(eq.sc, attempt, img);
		for (i = 0; i < cy->len; i++)
			din[i] = col0 + i < EQ_RAW_BYTES ? img[col0 + i] : 0xff;
	}
	return ret;
}

bool eq_fault_take(const struct hynix_rr_cycle *cy, int n)
{
	if (!eq.step || !eq.step->fault_cmd16)
		return false;
	if (n != 1 || cy[0].type != HYNIX_RR_CY_CMD || cy[0].byte != 0x16)
		return false;
	if (++eq.cmd16_seen != eq.step->fault_cmd16 &&
	    eq.step->fault_cmd16 != EQ_FAULT_EVERY)
		return false;
	eq_note("fault: 'C 16' transaction #%d of this step not executed, controller timeout",
		eq.cmd16_seen);
	return true;
}

static uint8_t page_mask(uint32_t row)
{
	if (eq.step && eq.step->kind == EQ_READ && eq.step->row == row)
		return eq.step->mask;
	return 0xff;
}

bool eq_page_read(uint32_t row, uint32_t col, uint32_t len, uint8_t *buf)
{
	const uint8_t seq[] = {
		HYNIX_RR_CY_CMD, HYNIX_RR_CY_ADDR, HYNIX_RR_CY_ADDR,
		HYNIX_RR_CY_ADDR, HYNIX_RR_CY_ADDR, HYNIX_RR_CY_ADDR,
		HYNIX_RR_CY_CMD, HYNIX_RR_CY_WAIT, HYNIX_RR_CY_DIN,
	};
	const uint8_t byte[] = {
		0x00, col & 0xff, (col >> 8) & 0xff, row & 0xff,
		(row >> 8) & 0xff, (row >> 16) & 0xff, 0x30, 0, 0,
	};
	struct hynix_rr_cycle cy;
	unsigned int i;
	uint8_t mask = page_mask(row);
	int lvl;
	bool ok;

	for (i = 0; i < sizeof(seq); i++) {
		cy.type = seq[i];
		cy.byte = byte[i];
		cy.len = seq[i] == HYNIX_RR_CY_DIN ? (uint16_t)len : 0;
		eq_bus_cycle(&cy, seq[i] == HYNIX_RR_CY_DIN ? buf : NULL);
	}
	lvl = hm_level(eq.chip, &eq.table);
	ok = lvl >= 0 && (mask >> lvl) & 1;
	if (lvl >= 0)
		eq_note("page 0x%05x read with the registers at level %d: %s",
			row, lvl, ok ? "ECC clean" : "uncorrectable");
	else
		eq_note("page 0x%05x read with registers matching no level: %s",
			row, ok ? "ECC clean" : "uncorrectable");
	return ok;
}

void eq_probe_result(uint32_t row, uint8_t *main, uint8_t *spare)
{
	unsigned int blk = row >> 8, pg = row & 0xff, i;

	if (eq.sc->saved_block && blk == eq.sc->saved_block && pg == 0) {
		for (i = 0; i < HYNIX_RR_SET_BYTES; i++) {
			main[i] = (&eq.table.val[0][0])[i];
			main[64 + i] = (uint8_t)~main[i];
		}
		spare[0] = 0x00;
		spare[1] = 0x4f;
		spare[2] = 0x4f;
		spare[3] = 0x42;
		eq_note("block %u page 0 holds a saved table (spare 00 4f 4f 42)", blk);
	} else {
		memset(spare, 0xff, 4);
		eq_note("block %u page 0 holds no saved table (spare ff ff ff ff)", blk);
	}
}

/* --- runner ----------------------------------------------------------------- */

/*
 * Run every scenario in a process of its own, so that each one starts from
 * the initial state of the code under test (the vendor code keeps its retry
 * count and table in globals). Returns the exit status for main().
 */
int eq_run_all(void (*run)(const struct eq_scenario *sc))
{
	unsigned int i;
	int status;
	pid_t pid;

	for (i = 0; i < eq_nscenarios; i++) {
		fflush(stdout);
		pid = fork();
		if (pid < 0) {
			perror("fork");
			return 2;
		}
		if (!pid) {
			run(&eq_scenarios[i]);
			fflush(stdout);
			_exit(0);
		}
		if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
		    WEXITSTATUS(status)) {
			printf("-- HARNESS FAILURE in %s (status 0x%x)\n\n",
			       eq_scenarios[i].id, status);
			fflush(stdout);
			return 1;
		}
	}
	return 0;
}
