/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SHIM_DELAY_H
#define SHIM_DELAY_H
void udelay(unsigned long us);	/* the test feeds a bus WAIT */
static inline void ndelay(unsigned long ns) { (void)ns; }
#endif
