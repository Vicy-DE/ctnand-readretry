/* SPDX-License-Identifier: GPL-2.0-or-later */
/* glibc errno.h includes <linux/errno.h> itself: pass on to the real one */
#include_next <linux/errno.h>
#include <errno.h>
