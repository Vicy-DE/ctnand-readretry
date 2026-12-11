// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Read-retry for the SK Hynix H27UCG8T2ATR-BC: portable core.
 * See hynix_rr.h for the interface and SPEC.md for the specification.
 *
 * Vendor references ("vendor :N") are line numbers of Allwinner's boot0
 * source nfc_for_boot0.c, source "V" of SPEC.md.
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

#include "hynix_rr.h"

#define ARRAY_LEN(a)	(sizeof(a) / sizeof((a)[0]))

/* --- chip identity (SPEC §1) ---------------------------------------------- */

static const u8 hynix_rr_chip_id[HYNIX_RR_ID_BYTES] = {
	0xad, 0xde, 0x94, 0xda, 0x74, 0xc4
};

static const char hynix_rr_model_prefix[] = "H27UCG8T2ATR";

/* @id: the READ ID bytes the NAND core stored, @len of them */
bool hynix_rr_id_matches(const u8 *id, unsigned int len)
{
	return len >= HYNIX_RR_ID_BYTES &&
	       !memcmp(id, hynix_rr_chip_id, HYNIX_RR_ID_BYTES);
}

/* @model: the name from the NAND core's ID table, may be NULL */
bool hynix_rr_model_matches(const char *model)
{
	return model && !strncmp(model, hynix_rr_model_prefix,
				 sizeof(hynix_rr_model_prefix) - 1);
}

bool hynix_rr_geometry_matches(u32 page_size, u32 oob_size, u32 block_size)
{
	return page_size == HYNIX_RR_PAGE_SIZE &&
	       oob_size == HYNIX_RR_OOB_SIZE &&
	       block_size == HYNIX_RR_BLOCK_SIZE;
}

/* --- sequences as data (SPEC §2, §3) -------------------------------------- */

/* SPEC §1; vendor :1220-1230 (read-retry mode 2) */
const u8 hynix_rr_reg_addr[HYNIX_RR_REGS] = {
	0xcc, 0xbf, 0xaa, 0xab, 0xcd, 0xad, 0xae, 0xaf
};

/* SPEC §3.1: enter the OTP page and read it; vendor :956-1040 */
const struct hynix_rr_op hynix_rr_otp_entry_ops[] = {
	{ .type = HYNIX_RR_OP_RESET, .cmd = HYNIX_RR_CMD_RESET },
	{ .type = HYNIX_RR_OP_CMD_ADDR_DOUT, .cmd = HYNIX_RR_CMD_SET_PARAM,
	  .addr = HYNIX_RR_OTP_REG_A, .data = HYNIX_RR_OTP_VAL_A },
	{ .type = HYNIX_RR_OP_ADDR, .addr = HYNIX_RR_OTP_REG_B },
	{ .type = HYNIX_RR_OP_DOUT, .data = HYNIX_RR_OTP_VAL_B },
	{ .type = HYNIX_RR_OP_CMD, .cmd = HYNIX_RR_CMD_APPLY },
	{ .type = HYNIX_RR_OP_CMD, .cmd = HYNIX_RR_CMD_OTP_1 },
	{ .type = HYNIX_RR_OP_CMD, .cmd = HYNIX_RR_CMD_OTP_2 },
	{ .type = HYNIX_RR_OP_CMD, .cmd = HYNIX_RR_CMD_OTP_3 },
	{ .type = HYNIX_RR_OP_READ_PAGE, .page = HYNIX_RR_OTP_PAGE,
	  .len = HYNIX_RR_HDR_BYTES },
	{ .type = HYNIX_RR_OP_DIN, .len = HYNIX_RR_OTP_BYTES },
};

const unsigned int hynix_rr_otp_entry_nops = ARRAY_LEN(hynix_rr_otp_entry_ops);

/* SPEC §3.2: leave the OTP page; vendor :1065-1075. Always sent. */
const struct hynix_rr_op hynix_rr_otp_exit_ops[] = {
	{ .type = HYNIX_RR_OP_RESET, .cmd = HYNIX_RR_CMD_RESET },
	{ .type = HYNIX_RR_OP_CMD_WAIT, .cmd = HYNIX_RR_CMD_OTP_EXIT },
};

const unsigned int hynix_rr_otp_exit_nops = ARRAY_LEN(hynix_rr_otp_exit_ops);

/* SPEC §5.2: first operation of a restore and of a write after a failed one */
const struct hynix_rr_op hynix_rr_reset_op = {
	.type = HYNIX_RR_OP_RESET, .cmd = HYNIX_RR_CMD_RESET,
};

/*
 * Allow-list of everything this code may put on the bus (SPEC §2). The
 * executors are only reached through hynix_rr_exec(), which refuses any
 * other operation. In particular no program (80h, 81h, 85h, 10h, 11h, 15h)
 * and no erase (60h, D0h, D1h) opcode can be emitted.
 */
bool hynix_rr_op_allowed(const struct hynix_rr_op *op)
{
	switch (op->type) {
	case HYNIX_RR_OP_RESET:
		return op->cmd == HYNIX_RR_CMD_RESET;
	case HYNIX_RR_OP_CMD:
		return op->cmd == HYNIX_RR_CMD_APPLY ||
		       op->cmd == HYNIX_RR_CMD_OTP_1 ||
		       op->cmd == HYNIX_RR_CMD_OTP_2 ||
		       op->cmd == HYNIX_RR_CMD_OTP_3;
	case HYNIX_RR_OP_CMD_WAIT:
		return op->cmd == HYNIX_RR_CMD_OTP_EXIT;
	case HYNIX_RR_OP_CMD_ADDR_DOUT:
		return op->cmd == HYNIX_RR_CMD_SET_PARAM;
	case HYNIX_RR_OP_ADDR:
	case HYNIX_RR_OP_DOUT:
		return true;
	case HYNIX_RR_OP_CMD_ADDR_DIN:
		return op->cmd == HYNIX_RR_CMD_GET_PARAM && op->len == 1;
	case HYNIX_RR_OP_READ_PAGE:
		return op->page == HYNIX_RR_OTP_PAGE &&
		       op->len == HYNIX_RR_HDR_BYTES;
	case HYNIX_RR_OP_DIN:
		return op->len == HYNIX_RR_OTP_BYTES;
	default:
		return false;
	}
}

/* Cycle list under construction; n runs on past max to report overflow */
struct cycle_list {
	struct hynix_rr_cycle *cy;
	int n;
	int max;
};

static void add_cycle(struct cycle_list *l, u8 type, u8 byte, u16 len)
{
	if (l->n < l->max) {
		l->cy[l->n].type = type;
		l->cy[l->n].byte = byte;
		l->cy[l->n].len = len;
	}
	l->n++;
}

static void add_cmd(struct cycle_list *l, u8 cmd)
{
	add_cycle(l, HYNIX_RR_CY_CMD, cmd, 0);
}

static void add_addr(struct cycle_list *l, u8 addr)
{
	add_cycle(l, HYNIX_RR_CY_ADDR, addr, 0);
}

static void add_dout(struct cycle_list *l, u8 data)
{
	add_cycle(l, HYNIX_RR_CY_DOUT, data, 0);
}

static void add_din(struct cycle_list *l, u16 len)
{
	add_cycle(l, HYNIX_RR_CY_DIN, 0, len);
}

static void add_wait(struct cycle_list *l)
{
	add_cycle(l, HYNIX_RR_CY_WAIT, 0, 0);
}

/*
 * The bus cycles of one operation (8-bit bus, 2 column and 3 row address
 * cycles as on this chip). This is the reference an executor is tested
 * against. Returns the number of cycles, or -EINVAL for an unknown type or
 * when @cy has fewer than that many (@max) entries.
 */
int hynix_rr_op_cycles(const struct hynix_rr_op *op,
		       struct hynix_rr_cycle *cy, int max)
{
	struct cycle_list l = { .cy = cy, .max = max };

	switch (op->type) {
	case HYNIX_RR_OP_RESET:
		add_cmd(&l, HYNIX_RR_CMD_RESET);
		add_wait(&l);
		break;
	case HYNIX_RR_OP_CMD:
		add_cmd(&l, op->cmd);
		break;
	case HYNIX_RR_OP_CMD_WAIT:
		add_cmd(&l, op->cmd);
		add_wait(&l);
		break;
	case HYNIX_RR_OP_CMD_ADDR_DOUT:
		add_cmd(&l, op->cmd);
		add_addr(&l, op->addr);
		add_dout(&l, op->data);
		break;
	case HYNIX_RR_OP_ADDR:
		add_addr(&l, op->addr);
		break;
	case HYNIX_RR_OP_DOUT:
		add_dout(&l, op->data);
		break;
	case HYNIX_RR_OP_CMD_ADDR_DIN:
		add_cmd(&l, op->cmd);
		add_addr(&l, op->addr);
		add_din(&l, op->len);
		break;
	case HYNIX_RR_OP_READ_PAGE:
		add_cmd(&l, HYNIX_RR_CMD_READ0);
		add_addr(&l, 0x00);			/* column, low */
		add_addr(&l, 0x00);			/* column, high */
		add_addr(&l, op->page & 0xff);
		add_addr(&l, (op->page >> 8) & 0xff);
		add_addr(&l, (op->page >> 16) & 0xff);
		add_cmd(&l, HYNIX_RR_CMD_READSTART);
		add_wait(&l);
		add_din(&l, op->len);
		break;
	case HYNIX_RR_OP_DIN:
		add_din(&l, op->len);
		break;
	default:
		return -EINVAL;
	}
	return l.n <= max ? l.n : -EINVAL;
}

/*
 * SPEC §5: level @level = table row @level, one register per
 * 36h/addr/data + 16h frame, in hynix_rr_reg_addr order.
 * Vendor _vender_set_param() :845-884, called from NFC_ReadRetry() :1147.
 */
unsigned int hynix_rr_build_set_level(const struct hynix_rr_table *t,
				      unsigned int level,
				      struct hynix_rr_op *ops)
{
	unsigned int i, n = 0;

	if (level >= HYNIX_RR_LEVELS)
		return 0;
	for (i = 0; i < HYNIX_RR_REGS; i++) {
		ops[n++] = (struct hynix_rr_op) {
			.type = HYNIX_RR_OP_CMD_ADDR_DOUT,
			.cmd = HYNIX_RR_CMD_SET_PARAM,
			.addr = hynix_rr_reg_addr[i],
			.data = t->val[level][i],
		};
		ops[n++] = (struct hynix_rr_op) {
			.type = HYNIX_RR_OP_CMD,
			.cmd = HYNIX_RR_CMD_APPLY,
		};
	}
	return n;
}

/* SPEC §7 (diagnostic only): 37h/addr/1 byte per register; vendor :806-827 */
unsigned int hynix_rr_build_get_regs(struct hynix_rr_op *ops)
{
	unsigned int i;

	for (i = 0; i < HYNIX_RR_REGS; i++)
		ops[i] = (struct hynix_rr_op) {
			.type = HYNIX_RR_OP_CMD_ADDR_DIN,
			.cmd = HYNIX_RR_CMD_GET_PARAM,
			.addr = hynix_rr_reg_addr[i],
			.len = 1,
		};
	return HYNIX_RR_REGS;
}

/* --- table (SPEC §4) ------------------------------------------------------ */

/*
 * SPEC §4. Header 08 08 (vendor :1031). Copy j = otp[128j..128j+127]:
 * 64 values, then their 64 inverses (vendor :1042-1060). Value byte
 * 8 * level + reg (vendor :1128, NFC_GetOTPValue :1253-1255).
 * Stricter than the vendor, which takes the first intact copy: at least
 * HYNIX_RR_MIN_INTACT copies must be intact, all intact copies must agree,
 * and a table whose levels are all equal is refused. The OTP page is read
 * without ECC, and a wrong level 0 would shift every normal read.
 *
 * @info is always filled in (for the refusal report); @t only on
 * HYNIX_RR_TABLE_OK.
 */
enum hynix_rr_verdict hynix_rr_parse(const u8 *hdr, const u8 *otp,
				     struct hynix_rr_table *t,
				     struct hynix_rr_parse_info *info)
{
	const u8 *used = NULL;
	enum hynix_rr_verdict v = HYNIX_RR_TABLE_OK;
	unsigned int i, j, l;

	memset(info, 0, sizeof(*info));
	info->hdr[0] = hdr[0];
	info->hdr[1] = hdr[1];
	info->used_copy = 0xff;

	for (j = 0; j < HYNIX_RR_COPIES; j++) {
		const u8 *p = otp + j * HYNIX_RR_COPY_BYTES;

		info->first_bad[j] = 0xff;
		for (i = 0; i < HYNIX_RR_SET_BYTES; i++) {
			if ((u8)(p[i] ^ p[i + HYNIX_RR_SET_BYTES]) != 0xff) {
				info->first_bad[j] = i;
				break;
			}
		}
		if (i == HYNIX_RR_SET_BYTES) {
			info->intact_mask |= 1u << j;
			info->nintact++;
		}
	}

	if (hdr[0] != HYNIX_RR_LEVELS || hdr[1] != HYNIX_RR_REGS) {
		v = HYNIX_RR_BAD_HEADER;
		goto out;
	}
	if (info->nintact < HYNIX_RR_MIN_INTACT) {
		v = HYNIX_RR_TOO_FEW_COPIES;
		goto out;
	}
	for (j = 0; j < HYNIX_RR_COPIES; j++) {
		const u8 *p = otp + j * HYNIX_RR_COPY_BYTES;

		if (!(info->intact_mask & (1u << j)))
			continue;
		if (!used) {
			used = p;
			info->used_copy = j;
		} else if (memcmp(used, p, HYNIX_RR_SET_BYTES)) {
			v = HYNIX_RR_COPIES_DIFFER;
			goto out;
		}
	}
	for (l = 1; l < HYNIX_RR_LEVELS; l++)
		if (memcmp(used, used + l * HYNIX_RR_REGS, HYNIX_RR_REGS))
			break;
	if (l == HYNIX_RR_LEVELS) {
		v = HYNIX_RR_TABLE_FLAT;
		goto out;
	}
	memcpy(t->val, used, HYNIX_RR_SET_BYTES);
out:
	info->verdict = v;
	return v;
}

const char *hynix_rr_verdict_str(unsigned int verdict)
{
	switch (verdict) {
	case HYNIX_RR_TABLE_OK:
		return "ok";
	case HYNIX_RR_BAD_HEADER:
		return "header is not 08 08";
	case HYNIX_RR_TOO_FEW_COPIES:
		return "fewer than 2 copies match their inverse";
	case HYNIX_RR_COPIES_DIFFER:
		return "intact copies differ";
	case HYNIX_RR_TABLE_FLAT:
		return "all levels are identical";
	default:
		return "?";
	}
}

/* --- procedures ----------------------------------------------------------- */

/* The only way to the executor: nothing outside the allow-list passes */
int hynix_rr_exec(const struct hynix_rr_io *io, const struct hynix_rr_op *op,
		  u8 *buf)
{
	if (!hynix_rr_op_allowed(op))
		return -EINVAL;
	return io->exec(io->ctx, op, buf);
}

/*
 * SPEC §3: one OTP read. Stops at the first failing entry operation; the
 * exit sequence is sent in every case, each of its operations even if the
 * previous one failed. Returns the first error.
 */
int hynix_rr_read_otp(const struct hynix_rr_io *io, u8 *hdr, u8 *otp)
{
	unsigned int i;
	int ret = 0, r;

	for (i = 0; i < hynix_rr_otp_entry_nops && !ret; i++) {
		const struct hynix_rr_op *op = &hynix_rr_otp_entry_ops[i];
		u8 *buf = NULL;

		if (op->type == HYNIX_RR_OP_READ_PAGE)
			buf = hdr;
		else if (op->type == HYNIX_RR_OP_DIN)
			buf = otp;
		ret = hynix_rr_exec(io, op, buf);
	}
	for (i = 0; i < hynix_rr_otp_exit_nops; i++) {
		r = hynix_rr_exec(io, &hynix_rr_otp_exit_ops[i], NULL);
		if (!ret)
			ret = r;
	}
	return ret;
}

/*
 * SPEC §5: write row @level of @t to the eight registers. Stops at the first
 * failing operation; the registers are then partly written and a restore
 * must follow.
 */
int hynix_rr_write_level(const struct hynix_rr_io *io,
			 const struct hynix_rr_table *t, unsigned int level)
{
	struct hynix_rr_op ops[HYNIX_RR_SET_LEVEL_OPS];
	unsigned int i, n;
	int ret;

	n = hynix_rr_build_set_level(t, level, ops);
	if (!n)
		return -EINVAL;
	for (i = 0; i < n; i++) {
		ret = hynix_rr_exec(io, &ops[i], NULL);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * SPEC §5.2: restore initiated by the platform code (stale level, unload,
 * reboot, before booting an OS). FFh first, so that a parameter frame left
 * open by an aborted write cannot take the first register, then level 0.
 */
int hynix_rr_restore_defaults(const struct hynix_rr_io *io,
			      const struct hynix_rr_table *t)
{
	int ret;

	ret = hynix_rr_exec(io, &hynix_rr_reset_op, NULL);
	if (ret)
		return ret;
	return hynix_rr_write_level(io, t, 0);
}

/* SPEC §7 (diagnostic only): read the eight registers into @regs */
int hynix_rr_read_regs(const struct hynix_rr_io *io, u8 *regs)
{
	struct hynix_rr_op ops[HYNIX_RR_GET_REGS_OPS];
	unsigned int i, n;
	int ret;

	n = hynix_rr_build_get_regs(ops);
	for (i = 0; i < n; i++) {
		ret = hynix_rr_exec(io, &ops[i], &regs[i]);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * SPEC §3-§5: up to HYNIX_RR_OTP_ATTEMPTS OTP reads (vendor :1279-1285)
 * until the table validates, then write level 0 (vendor
 * NFC_SetDefaultParam() :1306-1327, called after NFC_GetDefaultParam() by
 * nand_simple_for_boot0.c:366-367).
 *
 * A bus error during an OTP read is a failed attempt like an invalid table
 * (SPEC §3.3): hynix_rr_read_otp() has stopped at the failing operation and
 * sent the exit sequence, and the next attempt starts with FFh, so no
 * parameter frame stays open in between. A bus error in the level-0 write
 * ends the procedure.
 *
 * Returns 0; or, if no attempt validated, the bus error of the last attempt
 * or -EBADMSG if that attempt read a table that is invalid. In both failure
 * cases nothing is written after the final exit sequence (SPEC §3.3
 * deviation 2, §8).
 */
int hynix_rr_init_chip(const struct hynix_rr_io *io, u8 *hdr, u8 *otp,
		       struct hynix_rr_table *t, struct hynix_rr_probe *res)
{
	int ret = -EBADMSG;

	memset(res, 0, sizeof(*res));
	while (ret && res->attempts < HYNIX_RR_OTP_ATTEMPTS) {
		res->attempts++;
		ret = hynix_rr_read_otp(io, hdr, otp);
		if (ret) {
			res->bus_error = ret;
			res->bus_errors++;
			continue;
		}
		if (hynix_rr_parse(hdr, otp, t, &res->info) != HYNIX_RR_TABLE_OK)
			ret = -EBADMSG;
	}
	if (ret)
		return ret;

	ret = hynix_rr_write_level(io, t, 0);
	if (ret) {
		res->bus_error = ret;
		res->bus_errors++;
	}
	return ret;
}

/* --- level tracking and accounting (SPEC §6) ------------------------------ */

/* Call after level 0 was written: hynix_rr_init_chip() returned 0 */
void hynix_rr_state_init(struct hynix_rr_state *s)
{
	memset(s, 0, sizeof(*s));	/* level 0, no sequence, not stale */
}

/*
 * Record a register write: level @level was requested by @origin and the
 * write succeeded (@ok) or stopped half-way.
 */
void hynix_rr_note_set(struct hynix_rr_state *s, int level, bool ok,
		       enum hynix_rr_origin origin)
{
	if (!ok) {
		s->st.set_errors++;
		if (s->in_seq)
			s->st.set_aborts++;
		s->in_seq = false;
		s->level = HYNIX_RR_LEVEL_UNKNOWN;
		s->stale = true;
		return;
	}

	if (origin == HYNIX_RR_BY_MODULE) {
		if (level == 0 && s->stale)
			s->st.stale_restores++;
		s->in_seq = false;
		s->stale = false;
		s->level = level;
		return;
	}

	/* the NAND core: 1, 2, .., n-1 after failures, then 0 */
	if (level == 0) {
		if (s->in_seq)
			s->st.out_of_order++;	/* ended without an outcome */
		s->in_seq = false;
	} else if (level == 1) {
		if (s->in_seq)
			s->st.out_of_order++;
		s->st.sequences++;
		s->in_seq = true;
	} else {
		if (!s->in_seq || s->level != level - 1)
			s->st.out_of_order++;
		s->in_seq = true;
	}
	s->stale = false;
	s->level = level;
}

/* Record the outcome of one ECC page (or subpage) read */
void hynix_rr_note_read(struct hynix_rr_state *s,
			enum hynix_rr_read_result r)
{
	if (!s->in_seq) {
		if (s->level != 0)
			s->st.stale_reads++;
		return;
	}

	s->st.attempts++;
	switch (r) {
	case HYNIX_RR_READ_OK:
		s->st.recovered++;
		if (s->level > 0 && s->level < HYNIX_RR_LEVELS)
			s->st.recovered_at[s->level]++;
		s->in_seq = false;
		break;
	case HYNIX_RR_READ_ECC_FAIL:
		if (s->level == HYNIX_RR_LEVELS - 1) {
			s->st.exhausted++;
			s->in_seq = false;
		}
		break;
	case HYNIX_RR_READ_IO_ERR:
		s->st.io_aborts++;
		s->in_seq = false;
		s->stale = true;
		break;
	}
}

/*
 * The body of the NAND core's setup_read_retry() hook, shared by both glues
 * (SPEC §5.1): range check, register write, accounting.
 *
 * The write is skipped when the chip is known to hold @level already: the
 * last write of that level completed and nothing was written since. The
 * core's own stepping (1, 2, .., 7, 0) never asks for the current level; this
 * only happens when a read error left the chip at level 1 and the next
 * failing page starts its sequence before the glue's restore ran. Restores
 * do not come through here and are always written (SPEC §5.2).
 *
 * After a failed write the level is unknown and the failed write may have
 * left a parameter frame open (36h, address, data sent, 16h not). The next
 * level, whichever the core asks for, is then written like a restore: FFh
 * and wait first, so that the open frame cannot take the first register
 * (SPEC §5.2), then all eight registers (SPEC §5).
 */
int hynix_rr_setup_read_retry(const struct hynix_rr_io *io,
			      const struct hynix_rr_table *t,
			      struct hynix_rr_state *s, int level)
{
	int ret = 0;

	if (level < 0 || level >= HYNIX_RR_LEVELS)
		return -EINVAL;
	if (s->level == level) {
		s->st.set_skipped++;
	} else {
		if (s->level == HYNIX_RR_LEVEL_UNKNOWN)
			ret = hynix_rr_exec(io, &hynix_rr_reset_op, NULL);
		if (!ret)
			ret = hynix_rr_write_level(io, t, level);
	}
	hynix_rr_note_set(s, level, !ret, HYNIX_RR_BY_CORE);
	return ret;
}
