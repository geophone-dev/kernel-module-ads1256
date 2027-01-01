# Out-of-tree build of the ADS1255/ADS1256 IIO driver.
#
#   make                                  # for the running kernel
#   make KERNEL_SRC=/path/to/linux        # cross: add ARCH=arm64 CROSS_COMPILE=...
#   make dtbo                             # build the Waveshare overlay
#
# KERNEL_SRC is what Yocto's module.bbclass passes.

KERNEL_SRC ?= /lib/modules/$(shell uname -r)/build
SRC := $(shell pwd)
DTC ?= dtc

all: modules

modules:
	$(MAKE) -C $(KERNEL_SRC) M=$(SRC) modules

modules_install:
	$(MAKE) -C $(KERNEL_SRC) M=$(SRC) modules_install

dtbo: overlays/ads1256-waveshare.dtbo

overlays/%.dtbo: overlays/%.dts
	$(DTC) -@ -I dts -O dtb -Wno-unit_address_vs_reg -o $@ $<

clean:
	$(MAKE) -C $(KERNEL_SRC) M=$(SRC) clean
	rm -f overlays/*.dtbo

.PHONY: all modules modules_install dtbo clean
