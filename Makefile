# SPDX-License-Identifier: GPL-2.0-only
# Out-of-tree build of every kernel driver in this repository and their overlays.
#
#   make                                  # modules for the running kernel (on the Pi)
#   make KDIR=/path/to/linux ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
#   make dtbo                             # all device tree overlays
#   sudo make install                     # modules + overlays, then: sudo depmod -a
#
# Yocto's module.bbclass passes KERNEL_SRC and calls "modules" and "modules_install".
# Each driver directory also builds alone: make -C ti-ads1262

KERNEL_SRC ?= /lib/modules/$(shell uname -r)/build
KDIR ?= $(KERNEL_SRC)
OVERLAY_DIR ?= $(firstword $(wildcard /boot/firmware/overlays /boot/overlays))

DTBOS := ads1256/ads1256-waveshare.dtbo ti-ads1262/ads1263-waveshare.dtbo

all: modules

modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

modules_install:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install

dtbo: $(DTBOS)

ads1256/ads1256-waveshare.dtbo: ads1256/ads1256-waveshare-overlay.dts
	$(MAKE) -C ads1256 dtbo

ti-ads1262/ads1263-waveshare.dtbo: ti-ads1262/ads1263-waveshare-overlay.dts
	$(MAKE) -C ti-ads1262 ads1263-waveshare.dtbo

install: modules_install dtbo
	@test -n "$(OVERLAY_DIR)" || { echo "no overlay directory, set OVERLAY_DIR"; exit 1; }
	install -m 0644 $(DTBOS) $(OVERLAY_DIR)/

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f $(DTBOS)

.PHONY: all modules modules_install dtbo install clean
