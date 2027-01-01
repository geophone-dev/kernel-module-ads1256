# SPDX-License-Identifier: GPL-2.0-only
# Out-of-tree build of the ADS1255/ADS1256 IIO driver alone. The top-level Makefile
# builds every driver of the repository at once.
#
#   make                                  # for the running kernel
#   make KDIR=/path/to/linux              # cross: add ARCH=arm64 CROSS_COMPILE=...
#   make dtbo                             # build the Waveshare overlay

KERNEL_SRC ?= /lib/modules/$(shell uname -r)/build
KDIR ?= $(KERNEL_SRC)
DTC ?= dtc

DTBO := ads1256-waveshare.dtbo

all: modules

modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

modules_install:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install

dtbo: $(DTBO)

$(DTBO): ads1256-waveshare-overlay.dts
	$(DTC) -@ -I dts -O dtb -Wno-unit_address_vs_reg -o $@ $<

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f $(DTBO)

.PHONY: all modules modules_install dtbo clean
