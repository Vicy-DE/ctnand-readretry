/* SPDX-License-Identifier: GPL-2.0-or-later */
/* TEST ONLY: just enough of U-Boot to compile uboot/nand_hynix_rr.c */
#ifndef SHIM_COMMON_H
#define SHIM_COMMON_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

extern bool ub_quiet;	/* uboot_env.c: drop the glue's console output */
#define printf(...)	(ub_quiet ? 0 : printf(__VA_ARGS__))
#define pr_debug(...)	do { } while (0)
#endif
