/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Vendor-equivalence test: what the vendor driver and the new code share.
 *
 *  - the scenarios (eq_scenarios[]): OTP content, retry table, and a list of
 *    steps (init, set level, read a page, exit) that each side maps onto its
 *    own API;
 *  - the chip: test/hynix_model.c, fed through eq_bus_cycle(), which prints
 *    every bus cycle in the format of test/wire_trace.golden;
 *  - the page read (eq_page_read()): the ECC page read is the controller
 *    driver's, not part of either read-retry implementation, so both sides use
 *    this one. A page decodes iff the eight registers hold row L of the chip's
 *    table and bit L of the page's good-level mask is set;
 *  - fault injection (eq_fault_take()) and OTP read noise, identical for both;
 *  - independent oracles for the two table acceptance rules (eq_rule_*()).
 *
 * Trace lines: "== id | title" starts a scenario, "# step ..." a step,
 * "# meta ..." are scenario facts (identical on both sides, used by
 * compare.py), "# note ..." and "# vendor-log ..." are informational, the
 * bus cycles are "C xx", "A xx", "O xx", "I n", "W", and "-- ..." ends it.
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#ifndef EQ_COMMON_H
#define EQ_COMMON_H

#include <stdbool.h>
#include <stdint.h>

#include "hynix_rr.h"
#include "hynix_model.h"

#define EQ_RAW_BYTES	HYNIX_RR_RAW_BYTES
#define EQ_PAGE_BYTES	8192u
#define EQ_MAX_STEPS	16
#define EQ_FAULT_EVERY	(-1)

enum eq_step_kind {
	EQ_END = 0,
	EQ_INIT,	/* read the OTP table, write level 0 */
	EQ_SET,		/* set retry level .arg */
	EQ_READ,	/* read page .row, which decodes at the levels in .mask */
	EQ_EXIT,	/* restore the defaults before leaving */
};

enum eq_entry {
	EQ_ENTRY_OTP = 0,	/* vendor: NFC_GetDefaultParam + NFC_SetDefaultParam */
	EQ_ENTRY_BOOT0,		/* vendor: PHY_GetDefaultParam (blocks 8..11 first) */
};

enum eq_table_kind {
	TBL_EXAMPLE = 0,	/* hm_example_table(0x58), as in the other tests */
	TBL_EDGES,		/* only 00 7f 80 ff 01 7e 81 fe */
	TBL_NEGATIVE,		/* levels 1..7 = level 0 - 6L (mod 256) */
	TBL_SIGN,		/* rows cross 7f/80 and ff/00 */
	TBL_RANDOM1,
	TBL_RANDOM2,
	TBL_RANDOM3,
	TBL_RANDOM4,
};

enum eq_otp_kind {
	OTP_GOOD = 0,		/* header 08 08, 8 intact copies */
	OTP_BAD_COPY0,		/* copy 0 fails its inverse check, 7 intact */
	OTP_ALL_BAD,		/* every copy fails, on every read */
	OTP_TRANSIENT2,		/* reads 1 and 2: every copy fails; then good */
	OTP_SINGLE_INTACT,	/* only copy 3 intact */
	OTP_COPIES_DIFFER,	/* copies 0 and 1 intact, differ in level 0 */
	OTP_FLAT,		/* 8 intact copies of a table with 8 equal rows */
	OTP_BAD_HEADER,		/* header 08 07, 8 intact copies */
};

struct eq_step {
	unsigned char kind;	/* enum eq_step_kind */
	int arg;		/* EQ_SET: level */
	uint32_t row;		/* EQ_READ: row address */
	uint8_t mask;		/* EQ_READ: levels at which the page decodes */
	int fault_cmd16;	/* EQ_INIT, EQ_SET: the n-th "C 16" transaction of
				   the step times out; EQ_FAULT_EVERY: all */
};

struct eq_scenario {
	const char *id;
	const char *title;
	unsigned char table;		/* enum eq_table_kind */
	unsigned char otp;		/* enum eq_otp_kind */
	unsigned char entry;		/* enum eq_entry */
	unsigned char saved_block;	/* EQ_ENTRY_BOOT0: block 8..11 holding a
					   saved table, 0 = none */
	const char *uboot_na;		/* why U-Boot cannot run it, or NULL */
	struct eq_step steps[EQ_MAX_STEPS];
};

extern const struct eq_scenario eq_scenarios[];
extern const unsigned int eq_nscenarios;

typedef int (*eq_chip_fn)(struct hm_chip *c, const struct hynix_rr_cycle *cy,
			  uint8_t *din);

/* state of the scenario being run */
struct eq_state {
	const struct eq_scenario *sc;
	struct hynix_rr_table table;	/* what the chip's OTP holds */
	struct hm_chip *chip;
	eq_chip_fn chip_cycle;
	unsigned long ncycles;
	const struct eq_step *step;	/* current step */
	int cmd16_seen;			/* "C 16" transactions in this step */
};

extern struct eq_state eq;

/* run(@sc) for every scenario, each in its own process; main()'s status */
int eq_run_all(void (*run)(const struct eq_scenario *sc));

/* scenario set-up: builds the table and OTP, initialises @chip */
void eq_begin(const struct eq_scenario *sc, struct hm_chip *chip,
	      eq_chip_fn chip_cycle);
void eq_step(unsigned int idx);
void eq_end(void);
void eq_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* every bus cycle of both sides goes through here */
int eq_bus_cycle(const struct hynix_rr_cycle *cy, uint8_t *din);

/* a transaction of @n cycles is about to be issued: true = drop it */
bool eq_fault_take(const struct hynix_rr_cycle *cy, int n);

/* ECC page read of the platform: emits the cycles, returns true if clean */
bool eq_page_read(uint32_t row, uint32_t col, uint32_t len, uint8_t *buf);
/* vendor boot0's look into blocks 8..11: spare bytes and main data */
void eq_probe_result(uint32_t row, uint8_t *main, uint8_t *spare);

/* the OTP image the chip delivers on its @attempt-th read (1-based) */
void eq_otp_image(const struct eq_scenario *sc, unsigned int attempt,
		  uint8_t *img);
void eq_build_table(unsigned int kind, struct hynix_rr_table *t);

/* acceptance rules, written from V and SPEC §4; copy index or -1 */
int eq_rule_vendor(const uint8_t *img, const char **why);
int eq_rule_spec(const uint8_t *img, const char **why);

#endif
