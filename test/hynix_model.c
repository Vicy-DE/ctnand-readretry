// SPDX-License-Identifier: GPL-2.0-or-later
/* Bus-level chip model for tests; see hynix_model.h for the assumptions. */
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#include "hynix_model.h"

static void violation(struct hm_chip *c, const char *what, u8 byte)
{
	c->violations++;
	snprintf(c->last_violation, sizeof(c->last_violation),
		 "%s (byte %02x, state %d, cycle %u)", what, byte, c->st,
		 c->ncycles);
	if (!c->first_violation[0])
		memcpy(c->first_violation, c->last_violation,
		       sizeof(c->first_violation));
	c->st = HM_IDLE;
	c->nstaged = 0;
}

static bool is_program_or_erase(u8 cmd)
{
	switch (cmd) {
	case 0x80: case 0x81: case 0x85:	/* program / copyback / rnd in */
	case 0x10: case 0x11: case 0x15:	/* program confirm variants */
	case 0x1a:				/* multi-plane program confirm */
	case 0x60: case 0xd0: case 0xd1:	/* erase */
		return true;
	default:
		return false;
	}
}

void hm_init(struct hm_chip *c, const u8 *otp, const u8 *power_on)
{
	unsigned int i;

	memset(c, 0, sizeof(*c));
	memcpy(c->otp, otp, sizeof(c->otp));
	memcpy(c->power_on, power_on, sizeof(c->power_on));
	for (i = 0; i < HYNIX_RR_REGS; i++)
		c->reg[hynix_rr_reg_addr[i]] = power_on[i];
	memcpy(c->applied, c->reg, sizeof(c->applied));
	c->st = HM_IDLE;
}

static void commit_frame(struct hm_chip *c)
{
	unsigned int i;

	for (i = 0; i < c->nstaged; i++)
		c->reg[c->staged_addr[i]] = c->staged_val[i];
	c->commits++;
	/* OTP unlock frame: exactly FFh=40h, CCh=4Dh (vendor :962-986) */
	if (c->nstaged == 2 &&
	    c->staged_addr[0] == HYNIX_RR_OTP_REG_A &&
	    c->staged_val[0] == HYNIX_RR_OTP_VAL_A &&
	    c->staged_addr[1] == HYNIX_RR_OTP_REG_B &&
	    c->staged_val[1] == HYNIX_RR_OTP_VAL_B)
		c->otp_stage = 1;
	else
		c->otp_stage = 0;
	c->nstaged = 0;
	c->st = HM_IDLE;
}

static u8 page_byte(u32 row, unsigned int col)
{
	return (u8)(row * 31u + col * 7u + 0x5a);
}

static void do_cmd(struct hm_chip *c, u8 cmd)
{
	bool was_reset = c->after_reset;

	c->after_reset = false;

	if (is_program_or_erase(cmd)) {
		c->program_erase++;
		violation(c, "program/erase opcode", cmd);
		return;
	}
	if (cmd == HYNIX_RR_CMD_RESET) {
		c->st = HM_IDLE;
		c->nstaged = 0;
		c->otp_mode = false;
		c->otp_stage = 0;
		c->after_reset = true;
		return;
	}
	if (cmd == HYNIX_RR_CMD_OTP_EXIT) {
		if (!was_reset)
			violation(c, "38h not directly after FFh", cmd);
		else
			c->otp_exits++;
		c->st = HM_IDLE;
		return;
	}

	/*
	 * Status polling (the core's nand_soft_waitrdy() without R/B): 70h,
	 * status bytes, then 00h. 00h returns to data output if the status
	 * read interrupted a page read, and is transparent otherwise.
	 */
	if (c->allow_generic && c->st == HM_STATUS_OUT &&
	    cmd == HYNIX_RR_CMD_READ0) {
		c->after_reset = was_reset;
		c->st = c->status_in_read ? HM_DATA_OUT : HM_IDLE;
		return;
	}
	if (c->allow_generic && c->st == HM_READ_WANT_ADDR && !c->naddr)
		c->st = HM_IDLE;

	switch (c->st) {
	case HM_SETP_WANT_ADDR_OR_END:
		if (cmd == HYNIX_RR_CMD_APPLY) {
			commit_frame(c);
			return;
		}
		violation(c, "parameter frame not ended by 16h", cmd);
		return;
	case HM_SETP_WANT_ADDR:
	case HM_SETP_WANT_DATA:
	case HM_GETP_WANT_ADDR:
	case HM_GETP_WANT_DIN:
	case HM_READ_WANT_ADDR:
		violation(c, "command inside a transaction", cmd);
		return;
	case HM_READ_WANT_30:
		if (cmd != HYNIX_RR_CMD_READSTART) {
			violation(c, "expected 30h", cmd);
			return;
		}
		c->col = c->addr[0] | (c->addr[1] << 8);
		c->row = c->addr[2] | (c->addr[3] << 8) |
			 ((u32)c->addr[4] << 16);
		c->data_is_otp = c->otp_mode;
		if (!c->otp_mode)
			memcpy(c->applied, c->reg, sizeof(c->applied));
		if (c->otp_mode) {
			if (c->row != HYNIX_RR_OTP_PAGE)
				violation(c, "OTP mode, page is not 0x200",
					  (u8)c->row);
			c->otp_reads++;
		}
		c->st = HM_READ_WANT_WAIT;
		return;
	case HM_IDLE:
	case HM_READ_WANT_WAIT:
	case HM_DATA_OUT:
	case HM_ID_OUT:
	case HM_STATUS_OUT:
		break;
	case HM_ID_WANT_ADDR:
		violation(c, "command inside READ ID", cmd);
		return;
	}

	if (c->allow_generic && cmd == 0x90) {
		c->st = HM_ID_WANT_ADDR;
		return;
	}
	if (c->allow_generic && cmd == 0x70) {
		c->status_in_read = c->st == HM_DATA_OUT ||
				    c->st == HM_READ_WANT_WAIT;
		c->after_reset = was_reset;
		c->st = HM_STATUS_OUT;
		return;
	}

	switch (cmd) {
	case HYNIX_RR_CMD_SET_PARAM:
		c->st = HM_SETP_WANT_ADDR;
		c->nstaged = 0;
		c->otp_stage = 0;
		break;
	case HYNIX_RR_CMD_GET_PARAM:
		c->st = HM_GETP_WANT_ADDR;
		break;
	case HYNIX_RR_CMD_OTP_1:
	case HYNIX_RR_CMD_OTP_2:
	case HYNIX_RR_CMD_OTP_3: {
		unsigned int want = cmd == HYNIX_RR_CMD_OTP_1 ? 1 :
				    cmd == HYNIX_RR_CMD_OTP_2 ? 2 : 3;

		if (c->otp_stage != want) {
			violation(c, "OTP entry out of order", cmd);
			c->otp_stage = 0;
			break;
		}
		c->otp_stage++;
		if (c->otp_stage == 4)
			c->otp_mode = true;
		c->st = HM_IDLE;
		break;
	}
	case HYNIX_RR_CMD_READ0:
		c->st = HM_READ_WANT_ADDR;
		c->naddr = 0;
		break;
	case HYNIX_RR_CMD_APPLY:
		violation(c, "16h outside a parameter frame", cmd);
		break;
	default:
		violation(c, "unknown opcode", cmd);
		break;
	}
}

int hm_cycle(struct hm_chip *c, const struct hynix_rr_cycle *cy, u8 *din)
{
	unsigned int i;

	if (c->ncycles < HM_LOG_MAX)
		c->log[c->ncycles] = *cy;
	c->ncycles++;

	switch (cy->type) {
	case HYNIX_RR_CY_CMD:
		do_cmd(c, cy->byte);
		break;
	case HYNIX_RR_CY_ADDR:
		c->after_reset = false;
		switch (c->st) {
		case HM_SETP_WANT_ADDR:
		case HM_SETP_WANT_ADDR_OR_END:
			c->cur_addr = cy->byte;
			c->st = HM_SETP_WANT_DATA;
			break;
		case HM_GETP_WANT_ADDR:
			c->cur_addr = cy->byte;
			c->st = HM_GETP_WANT_DIN;
			break;
		case HM_READ_WANT_ADDR:
			c->addr[c->naddr++] = cy->byte;
			if (c->naddr == 5)
				c->st = HM_READ_WANT_30;
			break;
		case HM_ID_WANT_ADDR:
			c->id_addr = cy->byte;
			c->id_col = 0;
			c->st = HM_ID_OUT;
			break;
		default:
			violation(c, "unexpected address cycle", cy->byte);
		}
		break;
	case HYNIX_RR_CY_DOUT:
		c->after_reset = false;
		if (c->st != HM_SETP_WANT_DATA ||
		    c->nstaged >= sizeof(c->staged_addr)) {
			violation(c, "unexpected data-out cycle", cy->byte);
			break;
		}
		c->staged_addr[c->nstaged] = c->cur_addr;
		c->staged_val[c->nstaged] = cy->byte;
		c->nstaged++;
		c->st = HM_SETP_WANT_ADDR_OR_END;
		break;
	case HYNIX_RR_CY_DIN:
		if (c->st != HM_STATUS_OUT)	/* status polling is transparent */
			c->after_reset = false;
		if (c->st == HM_GETP_WANT_DIN && cy->len == 1) {
			if (din)
				din[0] = c->latch_on_read ? c->applied[c->cur_addr] :
							    c->reg[c->cur_addr];
			c->st = HM_IDLE;
			break;
		}
		if (c->st == HM_ID_OUT || c->st == HM_STATUS_OUT) {
			for (i = 0; i < cy->len; i++, c->id_col++) {
				u8 b = 0xe0;	/* status: ready, not protected */

				if (c->st == HM_ID_OUT)
					b = c->id_addr == 0 && c->id_col < 8 ?
					    c->id[c->id_col] : 0;
				if (din)
					din[i] = b;
			}
			break;
		}
		if (c->st != HM_DATA_OUT) {
			violation(c, "unexpected data-in cycle", 0);
			break;
		}
		for (i = 0; i < cy->len; i++, c->col++) {
			u8 b;

			if (c->data_is_otp)
				b = c->col < sizeof(c->otp) ? c->otp[c->col] : 0xff;
			else
				b = page_byte(c->row, c->col);
			if (din)
				din[i] = b;
		}
		break;
	case HYNIX_RR_CY_WAIT:
		if (c->st == HM_READ_WANT_WAIT)
			c->st = HM_DATA_OUT;
		else if (c->st != HM_IDLE && c->st != HM_STATUS_OUT)
			violation(c, "wait inside a transaction", 0);
		break;
	default:
		violation(c, "bad cycle type", cy->type);
		return -EINVAL;
	}
	return 0;
}

int hm_exec_op(struct hm_chip *c, const struct hynix_rr_op *op, u8 *buf)
{
	struct hynix_rr_cycle cy[HYNIX_RR_MAX_OP_CYCLES];
	int i, n;

	n = hynix_rr_op_cycles(op, cy, HYNIX_RR_MAX_OP_CYCLES);
	if (n < 0)
		return n;
	for (i = 0; i < n; i++)
		hm_cycle(c, &cy[i], cy[i].type == HYNIX_RR_CY_DIN ? buf : NULL);
	return 0;
}

int hm_cycle_str(const struct hynix_rr_cycle *cy, char *buf, size_t size)
{
	switch (cy->type) {
	case HYNIX_RR_CY_CMD:
		return snprintf(buf, size, "C %02x", cy->byte);
	case HYNIX_RR_CY_ADDR:
		return snprintf(buf, size, "A %02x", cy->byte);
	case HYNIX_RR_CY_DOUT:
		return snprintf(buf, size, "O %02x", cy->byte);
	case HYNIX_RR_CY_DIN:
		return snprintf(buf, size, "I %u", cy->len);
	case HYNIX_RR_CY_WAIT:
		return snprintf(buf, size, "W");
	default:
		return snprintf(buf, size, "? %u", cy->type);
	}
}

int hm_level(const struct hm_chip *c, const struct hynix_rr_table *t)
{
	int l, i;

	for (l = 0; l < HYNIX_RR_LEVELS; l++) {
		for (i = 0; i < HYNIX_RR_REGS; i++)
			if (c->reg[hynix_rr_reg_addr[i]] != t->val[l][i])
				break;
		if (i == HYNIX_RR_REGS)
			return l;
	}
	return -1;
}

void hm_make_otp(u8 *otp, const struct hynix_rr_table *t)
{
	const u8 *v = &t->val[0][0];
	unsigned int j, i;

	otp[0] = HYNIX_RR_LEVELS;
	otp[1] = HYNIX_RR_REGS;
	for (j = 0; j < HYNIX_RR_COPIES; j++) {
		u8 *p = otp + HYNIX_RR_HDR_BYTES + j * HYNIX_RR_COPY_BYTES;

		for (i = 0; i < HYNIX_RR_SET_BYTES; i++) {
			p[i] = v[i];
			p[i + HYNIX_RR_SET_BYTES] = (u8)~v[i];
		}
	}
}

void hm_example_table(struct hynix_rr_table *t, u8 seed)
{
	unsigned int l, r;

	for (l = 0; l < HYNIX_RR_LEVELS; l++)
		for (r = 0; r < HYNIX_RR_REGS; r++)
			t->val[l][r] = (u8)(seed + 3 * r - l * (r + 2));
}
