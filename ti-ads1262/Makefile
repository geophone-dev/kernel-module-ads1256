# SPDX-License-Identifier: GPL-2.0-or-later
# Out-of-tree build of ti-ads1262 (ADS1262/ADS1263 IIO driver) and the overlay for the
# Waveshare High-Precision AD HAT.
#
#   make                      # on the Pi, against the running kernel's headers
#   make KDIR=/path/to/linux ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
#   sudo make install         # module + overlay, then: sudo depmod -a
#
# Yocto builds the same Kbuild through module.bbclass (it sets KERNEL_SRC).

KERNEL_SRC ?= /lib/modules/$(shell uname -r)/build
KDIR ?= $(KERNEL_SRC)
OVERLAY_DIR ?= $(firstword $(wildcard /boot/firmware/overlays /boot/overlays))
DTC ?= dtc
CPP ?= cpp

DTS := ads1263-waveshare-overlay.dts
DTBO := ads1263-waveshare.dtbo

all: modules $(DTBO)

dtbo: $(DTBO)

modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

# The overlay needs only the two dt-bindings headers it includes; they are vendored in
# include/ so that the overlay builds without a kernel source tree.
$(DTBO): $(DTS)
	$(CPP) -nostdinc -undef -x assembler-with-cpp -I include $< | \
		$(DTC) -@ -I dts -O dtb -W no-unit_address_vs_reg -o $@ -

modules_install:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install

install: modules_install $(DTBO)
	@test -n "$(OVERLAY_DIR)" || { echo "no overlay directory, set OVERLAY_DIR"; exit 1; }
	install -m 0644 $(DTBO) $(OVERLAY_DIR)/

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f $(DTBO)

.PHONY: all dtbo modules modules_install install clean
