/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Bus-level model of the H27UCG8T2ATR parameter registers, the OTP page and
 * page reads, for tests only. It accepts NAND bus cycles (hynix_rr_cycle)
 * and enforces the protocol strictly: anything the read-retry code is not
 * supposed to send is counted as a violation.
 *
 * Model assumptions (not chip facts):
 *  - 36h starts a parameter frame of (address, data) pairs, 16h commits it.
 *  - 37h, address, 1 data byte out returns a register.
 *  - FFh ends OTP mode and aborts a frame, but keeps the register values.
 *  - OTP mode is entered only by the exact vendor sequence; 38h after FFh
 *    leaves it.
 *  - A page decodes cleanly at level L if the eight read-retry registers hold
 *    exactly row L of the OTP table and L is in the page's good-level mask.
 *  - Only with latch_on_read: 37h returns the values in use since the last
 *    array page read, not the ones written since (what board #1 showed,
 *    BENCH-TEST.md section 7).
 */
#ifndef HYNIX_MODEL_H
#define HYNIX_MODEL_H

#include "hynix_rr.h"

#define HM_LOG_MAX	4096

enum hm_state {
	HM_IDLE,
	HM_SETP_WANT_ADDR,	/* after 36h */
	HM_SETP_WANT_DATA,	/* after 36h + address */
	HM_SETP_WANT_ADDR_OR_END,	/* after a pair */
	HM_GETP_WANT_ADDR,	/* after 37h */
	HM_GETP_WANT_DIN,	/* after 37h + address */
	HM_READ_WANT_ADDR,	/* after 00h */
	HM_READ_WANT_30,	/* five address cycles seen */
	HM_READ_WANT_WAIT,	/* 30h seen */
	HM_DATA_OUT,		/* page register streaming out */
	HM_ID_WANT_ADDR,	/* after 90h (allow_generic only) */
	HM_ID_OUT,		/* READ ID bytes */
	HM_STATUS_OUT,		/* after 70h (allow_generic only) */
};

struct hm_chip {
	/* configuration */
	u8 otp[HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES];	/* as stored */
	u8 power_on[HYNIX_RR_REGS];	/* register values after power-up */
	bool allow_generic;	/* accept 90h, 70h and a bare 00h (core probe) */
	bool latch_on_read;	/* 37h returns the values of the last array read */
	u8 id[8];		/* READ ID at address 00h */

	/* registers (index = register address) and frame staging */
	u8 reg[256];
	u8 applied[256];	/* latch_on_read: in use since the last read */
	u8 staged_addr[32];
	u8 staged_val[32];
	unsigned int nstaged;
	u8 cur_addr;

	/* protocol state */
	enum hm_state st;
	unsigned int otp_stage;	/* 0 none, 1 regs set, 2..4 after 17h,04h,19h */
	bool otp_mode;
	bool after_reset;	/* last command was FFh */
	u8 addr[5];
	unsigned int naddr;
	u8 id_addr;
	unsigned int id_col;
	bool status_in_read;	/* 70h came during a page read: 00h resumes */
	u32 row;
	bool data_is_otp;
	unsigned int col;

	/* bookkeeping */
	unsigned int violations;
	unsigned int program_erase;	/* program or erase opcodes seen */
	unsigned int otp_reads;		/* OTP page transfers started */
	unsigned int otp_exits;		/* 38h after FFh */
	unsigned int commits;		/* 16h frames committed */
	unsigned int ncycles;
	struct hynix_rr_cycle log[HM_LOG_MAX];
	char last_violation[96];
	char first_violation[96];
};

void hm_init(struct hm_chip *c, const u8 *otp_hdr_and_table,
	     const u8 *power_on);
int hm_cycle(struct hm_chip *c, const struct hynix_rr_cycle *cy, u8 *din);
int hm_exec_op(struct hm_chip *c, const struct hynix_rr_op *op, u8 *buf);

/*
 * One logged cycle as text for the wire traces: "C xx" command latch,
 * "A xx" address latch, "O xx" data byte to the chip, "I n" n data bytes
 * from the chip, "W" wait for ready.
 */
#define HM_CYCLE_STR_MAX	16
int hm_cycle_str(const struct hynix_rr_cycle *cy, char *buf, size_t size);

/* level whose OTP row the registers hold, or -1 */
int hm_level(const struct hm_chip *c, const struct hynix_rr_table *t);
/* fill otp[2 + 1024] with header 08 08 and 8 intact copies of @t */
void hm_make_otp(u8 *otp, const struct hynix_rr_table *t);
/* a plausible table: level 0 = @base, levels 1..7 shifted down */
void hm_example_table(struct hynix_rr_table *t, u8 seed);

#endif
