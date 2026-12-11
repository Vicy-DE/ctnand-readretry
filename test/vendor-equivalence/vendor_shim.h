/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Pre-included (gcc -include) into the Allwinner boot0 sources when they are
 * built for this test. Nothing of the vendor code is copied here.
 *
 * It includes the vendor's own nfc.h (found through -I<vendor>/lib/src/include)
 * and then redefines only the register and SRAM accessors, so that every
 * access to the NAND controller goes to the mock controller of vendor_env.c
 * instead of memory at nand_io_base. Every other definition (register
 * offsets, bit names, NFC_CMD_LIST, prototypes) stays the vendor's. The
 * vendor files' own #include "../include/nfc.h" is then a no-op through the
 * header's include guard.
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#ifndef VENDOR_SHIM_H
#define VENDOR_SHIM_H

#include "nfc.h"

/* NFC_REG_xxx expand to __NFC_REG(offset): make that the bare offset */
#undef __NFC_REG
#define __NFC_REG(x)			(x)

#undef NFC_READ_REG
#undef NFC_WRITE_REG
#define NFC_READ_REG(reg)		vnfc_reg_read(reg)
#define NFC_WRITE_REG(reg, data)	vnfc_reg_write((reg), (data))

#undef NFC_READ_RAM_B
#undef NFC_WRITE_RAM_B
#undef NFC_READ_RAM_HW
#undef NFC_WRITE_RAM_HW
#undef NFC_READ_RAM_W
#undef NFC_WRITE_RAM_W
#define NFC_READ_RAM_B(ram)		vnfc_ram_read((ram), 1)
#define NFC_WRITE_RAM_B(ram, data)	vnfc_ram_write((ram), (data), 1)
#define NFC_READ_RAM_HW(ram)		vnfc_ram_read((ram), 2)
#define NFC_WRITE_RAM_HW(ram, data)	vnfc_ram_write((ram), (data), 2)
#define NFC_READ_RAM_W(ram)		vnfc_ram_read((ram), 4)
#define NFC_WRITE_RAM_W(ram, data)	vnfc_ram_write((ram), (data), 4)

__u32 vnfc_reg_read(__u32 offset);
void vnfc_reg_write(__u32 offset, __u32 value);
__u32 vnfc_ram_read(__u32 offset, unsigned int width);
void vnfc_ram_write(__u32 offset, __u32 value, unsigned int width);

/* OSAL functions the vendor code calls without a prototype in its headers */
void *NAND_Memcpy(void *dst, const void *src, unsigned int len);
void *NAND_Memset(void *dst, int c, unsigned int len);

#endif
