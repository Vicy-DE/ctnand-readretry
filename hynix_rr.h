/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Read-retry for the SK Hynix H27UCG8T2ATR-BC (ID ad de 94 da 74 c4).
 *
 * Portable core shared by the Linux module (ctnand_rr), the U-Boot patch (P6)
 * and the userspace tests. It holds the chip's identity, the command
 * sequences as data, the OTP table parser and validator, and the retry
 * accounting. It does no I/O of its own: every bus operation goes through
 * hynix_rr_io.exec(), which the caller implements for its NAND controller.
 *
 * SPEC.md next to this file is the normative description; the section
 * numbers ("SPEC §n") in the comments refer to it.
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#ifndef HYNIX_RR_H
#define HYNIX_RR_H

#ifdef __KERNEL__		/* Linux and U-Boot both define __KERNEL__ */
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#endif

/* --- chip identity (SPEC §1) ---------------------------------------------- */

#define HYNIX_RR_ID_BYTES	6
#define HYNIX_RR_PAGE_SIZE	8192u		/* data bytes per page */
#define HYNIX_RR_OOB_SIZE	640u		/* spare bytes per page */
#define HYNIX_RR_BLOCK_SIZE	(2u << 20)	/* bytes per erase block */

bool hynix_rr_id_matches(const u8 *id, unsigned int len);
bool hynix_rr_model_matches(const char *model);
bool hynix_rr_geometry_matches(u32 page_size, u32 oob_size, u32 block_size);

/* --- table geometry (SPEC §1, §4) ----------------------------------------- */

#define HYNIX_RR_LEVELS		8	/* level 0 = default, 1..7 = retry */
#define HYNIX_RR_REGS		8	/* registers per level */
#define HYNIX_RR_COPIES		8	/* copies of the table in the OTP page */
#define HYNIX_RR_SET_BYTES	(HYNIX_RR_LEVELS * HYNIX_RR_REGS)	/* 64 */
#define HYNIX_RR_COPY_BYTES	(2 * HYNIX_RR_SET_BYTES)	/* 128 */
#define HYNIX_RR_OTP_BYTES	(HYNIX_RR_COPIES * HYNIX_RR_COPY_BYTES)	/* 1024 */
#define HYNIX_RR_HDR_BYTES	2
/* one OTP read as the callers store it: the header, then the copies */
#define HYNIX_RR_RAW_BYTES	(HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES)
#define HYNIX_RR_OTP_PAGE	0x200	/* row address of the OTP page */
#define HYNIX_RR_OTP_ATTEMPTS	5	/* vendor: NFC_GetDefaultParam() */
#define HYNIX_RR_MIN_INTACT	2	/* agreeing intact copies required */

/* register addresses, in the order they are written and stored in a level */
extern const u8 hynix_rr_reg_addr[HYNIX_RR_REGS];

/* --- bus operations (SPEC §2) --------------------------------------------- */

/* Opcodes used by this code, and nothing else */
#define HYNIX_RR_CMD_READ0	0x00
#define HYNIX_RR_CMD_OTP_2	0x04
#define HYNIX_RR_CMD_APPLY	0x16
#define HYNIX_RR_CMD_OTP_1	0x17
#define HYNIX_RR_CMD_OTP_3	0x19
#define HYNIX_RR_CMD_READSTART	0x30
#define HYNIX_RR_CMD_SET_PARAM	0x36
#define HYNIX_RR_CMD_GET_PARAM	0x37
#define HYNIX_RR_CMD_OTP_EXIT	0x38
#define HYNIX_RR_CMD_RESET	0xff

/* Values written while entering the OTP page (SPEC §3.1) */
#define HYNIX_RR_OTP_REG_A	0xff
#define HYNIX_RR_OTP_VAL_A	0x40
#define HYNIX_RR_OTP_REG_B	0xcc
#define HYNIX_RR_OTP_VAL_B	0x4d

/*
 * One bus transaction. Each type is a fixed sequence of NAND bus cycles
 * (CLE = command latch, ALE = address latch, DOUT = host to chip, DIN = chip
 * to host). An executor must issue exactly these cycles, in this order, and
 * nothing in between. The cycles are listed by hynix_rr_op_cycles().
 */
enum hynix_rr_op_type {
	HYNIX_RR_OP_RESET = 1,		/* CLE FFh, wait ready */
	HYNIX_RR_OP_CMD,		/* CLE cmd */
	HYNIX_RR_OP_CMD_WAIT,		/* CLE cmd, wait ready */
	HYNIX_RR_OP_CMD_ADDR_DOUT,	/* CLE cmd, ALE addr, DOUT data */
	HYNIX_RR_OP_ADDR,		/* ALE addr */
	HYNIX_RR_OP_DOUT,		/* DOUT data */
	HYNIX_RR_OP_CMD_ADDR_DIN,	/* CLE cmd, ALE addr, DIN len */
	HYNIX_RR_OP_READ_PAGE,		/* CLE 00h, ALE x5, CLE 30h, wait, DIN len */
	HYNIX_RR_OP_DIN,		/* DIN len */
};

struct hynix_rr_op {
	u8 type;	/* enum hynix_rr_op_type */
	u8 cmd;
	u8 addr;
	u8 data;
	u16 len;	/* DIN bytes */
	u32 page;	/* READ_PAGE row address; column is always 0 */
};

/* Bus cycles, for tests and for printing the sequences */
enum hynix_rr_cycle_type {
	HYNIX_RR_CY_CMD = 1,
	HYNIX_RR_CY_ADDR,
	HYNIX_RR_CY_DOUT,
	HYNIX_RR_CY_DIN,
	HYNIX_RR_CY_WAIT,
};

struct hynix_rr_cycle {
	u8 type;	/* enum hynix_rr_cycle_type */
	u8 byte;	/* CMD, ADDR, DOUT */
	u16 len;	/* DIN */
};

#define HYNIX_RR_MAX_OP_CYCLES	9

/* The fixed sequences of SPEC §3, and the reset that starts a restore (§5.2) */
extern const struct hynix_rr_op hynix_rr_otp_entry_ops[];
extern const unsigned int hynix_rr_otp_entry_nops;
extern const struct hynix_rr_op hynix_rr_otp_exit_ops[];
extern const unsigned int hynix_rr_otp_exit_nops;
extern const struct hynix_rr_op hynix_rr_reset_op;

#define HYNIX_RR_SET_LEVEL_OPS	(2 * HYNIX_RR_REGS)
#define HYNIX_RR_GET_REGS_OPS	HYNIX_RR_REGS

struct hynix_rr_table;

bool hynix_rr_op_allowed(const struct hynix_rr_op *op);
int hynix_rr_op_cycles(const struct hynix_rr_op *op,
		       struct hynix_rr_cycle *cy, int max);
unsigned int hynix_rr_build_set_level(const struct hynix_rr_table *t,
				      unsigned int level,
				      struct hynix_rr_op *ops);
unsigned int hynix_rr_build_get_regs(struct hynix_rr_op *ops);

/* --- table (SPEC §4) ------------------------------------------------------ */

/* Validated table: val[level][register index] */
struct hynix_rr_table {
	u8 val[HYNIX_RR_LEVELS][HYNIX_RR_REGS];
};

enum hynix_rr_verdict {
	HYNIX_RR_TABLE_OK = 0,
	HYNIX_RR_BAD_HEADER,		/* header is not 08 08 */
	HYNIX_RR_TOO_FEW_COPIES,	/* < HYNIX_RR_MIN_INTACT pass the inverse check */
	HYNIX_RR_COPIES_DIFFER,		/* two intact copies disagree */
	HYNIX_RR_TABLE_FLAT,		/* all levels equal level 0 */
};

struct hynix_rr_parse_info {
	u8 hdr[HYNIX_RR_HDR_BYTES];
	u8 intact_mask;		/* bit j: copy j passes the inverse check */
	u8 used_copy;		/* copy taken into the table (lowest intact) */
	u8 nintact;		/* number of intact copies */
	u8 first_bad[HYNIX_RR_COPIES];	/* first failing byte, 0xff if intact */
	u8 verdict;		/* enum hynix_rr_verdict */
};

enum hynix_rr_verdict hynix_rr_parse(const u8 *hdr, const u8 *otp,
				     struct hynix_rr_table *t,
				     struct hynix_rr_parse_info *info);
const char *hynix_rr_verdict_str(unsigned int verdict);

/* --- procedures (all bus access through io->exec) ------------------------- */

/* Bus executor supplied by the platform glue */
struct hynix_rr_io {
	/*
	 * Issue @op on the selected chip. @buf receives op->len bytes for
	 * HYNIX_RR_OP_READ_PAGE, HYNIX_RR_OP_DIN and HYNIX_RR_OP_CMD_ADDR_DIN,
	 * and is NULL otherwise. Return 0 or a negative errno.
	 */
	int (*exec)(void *ctx, const struct hynix_rr_op *op, u8 *buf);
	void *ctx;
};

/* Result of hynix_rr_init_chip() */
struct hynix_rr_probe {
	unsigned int attempts;		/* OTP reads issued */
	unsigned int bus_errors;	/* attempts (or level-0 write) with a bus error */
	int bus_error;			/* the last executor error, 0 if none */
	struct hynix_rr_parse_info info;	/* of the last attempt that read a table */
};

int hynix_rr_exec(const struct hynix_rr_io *io, const struct hynix_rr_op *op,
		  u8 *buf);
int hynix_rr_read_otp(const struct hynix_rr_io *io, u8 *hdr, u8 *otp);
int hynix_rr_write_level(const struct hynix_rr_io *io,
			 const struct hynix_rr_table *t, unsigned int level);
int hynix_rr_restore_defaults(const struct hynix_rr_io *io,
			      const struct hynix_rr_table *t);
int hynix_rr_read_regs(const struct hynix_rr_io *io, u8 *regs);
int hynix_rr_init_chip(const struct hynix_rr_io *io, u8 *hdr, u8 *otp,
		       struct hynix_rr_table *t, struct hynix_rr_probe *res);

/* --- level tracking and accounting (SPEC §6) ------------------------------ */

#define HYNIX_RR_LEVEL_UNKNOWN	(-1)	/* a register write failed half-way */

enum hynix_rr_read_result {
	HYNIX_RR_READ_OK = 0,		/* no ECC failure in this read */
	HYNIX_RR_READ_ECC_FAIL,		/* ECC failure counted by the read */
	HYNIX_RR_READ_IO_ERR,		/* the read returned an error */
};

enum hynix_rr_origin {
	HYNIX_RR_BY_CORE = 0,		/* setup_read_retry() from the NAND core */
	HYNIX_RR_BY_MODULE,		/* restore or forced level by the glue */
};

struct hynix_rr_stats {
	unsigned long sequences;	/* core set level 1: a page entered retry */
	unsigned long attempts;		/* reads at a retry level in a sequence */
	unsigned long recovered;	/* sequences ended by a clean read */
	unsigned long recovered_at[HYNIX_RR_LEVELS];	/* [0] unused */
	unsigned long exhausted;	/* ECC failure at the last level */
	unsigned long io_aborts;	/* read error in a sequence (core aborts) */
	unsigned long set_errors;	/* failed register writes (any origin) */
	unsigned long set_aborts;	/* sequences ended by a failed write */
	unsigned long set_skipped;	/* core asked for the level already set */
	unsigned long stale_reads;	/* reads while left at a non-default level */
	unsigned long stale_restores;	/* level 0 written by the glue */
	unsigned long out_of_order;	/* core steps other than 0,1,..,7,0 */
};

struct hynix_rr_state {
	int level;		/* level in the chip, or HYNIX_RR_LEVEL_UNKNOWN */
	bool in_seq;		/* core sequence open: level 1 set, no outcome yet */
	bool stale;		/* chip left at a non-default level by an abort */
	struct hynix_rr_stats st;
};

void hynix_rr_state_init(struct hynix_rr_state *s);
void hynix_rr_note_set(struct hynix_rr_state *s, int level, bool ok,
		       enum hynix_rr_origin origin);
void hynix_rr_note_read(struct hynix_rr_state *s,
			enum hynix_rr_read_result r);
int hynix_rr_setup_read_retry(const struct hynix_rr_io *io,
			      const struct hynix_rr_table *t,
			      struct hynix_rr_state *s, int level);

#endif /* HYNIX_RR_H */
