# SPDX-License-Identifier: GPL-2.0
#
# ctnand_rr: out-of-tree kernel module plus userspace tests.
#
#   make KDIR=<kernel build dir>     build ctnand_rr.ko (default: cross, ARCH=arm)
#   make check                       build and run the userspace tests
#   make clean
#
# Kbuild reads the Kbuild file in this directory, not this Makefile. DKMS
# calls Kbuild directly (see dkms.conf), natively on the target.
# tools/build-kmod.sh builds copies against the Debian 6.12 and Armbian
# 6.18 trees and checks warnings and symbol versions.

KDIR		?= /lib/modules/$(shell uname -r)/build
ARCH		?= arm
CROSS_COMPILE	?= arm-linux-gnueabihf-
HOSTCC		?= gcc
USER_CFLAGS	?= -std=gnu11 -O2 -Wall -Wextra -Werror -I$(CURDIR)
USER_DIR	?= $(CURDIR)/build-user

KMAKE = $(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE)

CORE	:= hynix_rr.c hynix_rr.h
MODEL	:= test/hynix_model.c test/hynix_model.h test/testutil.h
NFC	:= test/sunxi_nfc_model.c test/sunxi_nfc_model.h
TESTS	:= $(USER_DIR)/test_otp_parse $(USER_DIR)/test_retry_model \
	   $(USER_DIR)/test_uboot_glue $(USER_DIR)/print_sequences

.PHONY: all modules clean check user

all: modules

modules:
	$(KMAKE) modules

$(USER_DIR):
	mkdir -p $@

$(USER_DIR)/%: test/%.c $(CORE) $(MODEL) | $(USER_DIR)
	$(HOSTCC) $(USER_CFLAGS) $< test/hynix_model.c hynix_rr.c -o $@

# U-Boot side of P6 against shim headers and the sunxi NFC model
$(USER_DIR)/test_uboot_glue: test/test_uboot_glue.c uboot/nand_hynix_rr.c $(CORE) $(MODEL) $(NFC) | $(USER_DIR)
	$(HOSTCC) $(USER_CFLAGS) -I$(CURDIR)/test/uboot_shim -I$(CURDIR)/test $< \
		uboot/nand_hynix_rr.c hynix_rr.c test/hynix_model.c test/sunxi_nfc_model.c -o $@

$(USER_DIR)/print_sequences: tools/print_sequences.c $(CORE) | $(USER_DIR)
	$(HOSTCC) $(USER_CFLAGS) $< hynix_rr.c -o $@

user: $(TESTS)

check: user
	$(USER_DIR)/test_otp_parse
	$(USER_DIR)/test_retry_model
	$(USER_DIR)/test_uboot_glue

clean:
	rm -rf $(USER_DIR)
	if [ -d "$(KDIR)" ]; then $(KMAKE) clean; fi
