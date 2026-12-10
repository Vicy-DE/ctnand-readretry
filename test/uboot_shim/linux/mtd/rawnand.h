/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * TEST ONLY: the parts of U-Boot 2023.01 include/linux/mtd/rawnand.h that
 * uboot/nand_hynix_rr.c uses, with the same names and meanings.
 */
#ifndef SHIM_RAWNAND_H
#define SHIM_RAWNAND_H
#include <stdbool.h>
#include <stdint.h>

#define NAND_NCE		0x01
#define NAND_CLE		0x02
#define NAND_ALE		0x04
#define NAND_CTRL_CHANGE	0x80
#define NAND_CMD_NONE		-1
#define NAND_CMD_READ0		0x00
#define NAND_CMD_READSTART	0x30
#define NAND_CMD_STATUS		0x70
#define NAND_CMD_RESET		0xff
#define NAND_NEED_SCRAMBLING	0x00002000
#define NAND_ROW_ADDR_3		0x00004000

struct mtd_info {
	const char *name;
	uint32_t writesize, oobsize, erasesize;
};

struct nand_id {
	uint8_t data[8];
	int len;
};

struct nand_chip {
	struct mtd_info mtd;	/* first, as nand_to_mtd() is a cast here */
	struct nand_id id;
	unsigned int options;
	int chip_delay;
	void (*cmd_ctrl)(struct mtd_info *mtd, int dat, unsigned int ctrl);
	int (*dev_ready)(struct mtd_info *mtd);
	void (*select_chip)(struct mtd_info *mtd, int chip);
	int (*setup_read_retry)(struct mtd_info *mtd, int retry_mode);
	int read_retries;
};

static inline struct nand_chip *mtd_to_nand(struct mtd_info *mtd)
{
	return (struct nand_chip *)mtd;
}

static inline struct mtd_info *nand_to_mtd(struct nand_chip *chip)
{
	return &chip->mtd;
}

int nand_reset_op(struct nand_chip *chip);
int nand_read_page_op(struct nand_chip *chip, unsigned int page,
		      unsigned int offset_in_page, void *buf, unsigned int len);
int nand_read_data_op(struct nand_chip *chip, void *buf, unsigned int len,
		      bool force_8bit);
int nand_write_data_op(struct nand_chip *chip, const void *buf,
		       unsigned int len, bool force_8bit);
void nand_wait_ready(struct mtd_info *mtd);

int nand_hynix_h27ucg8t2atr_rr_init(struct nand_chip *chip);
void nand_hynix_rr_quiesce(void);
#endif
