# kernel-modules

Out-of-tree Linux kernel drivers for the Geophone stations, with their device tree
overlays. All drivers are IIO drivers for seismic ADCs on a Raspberry Pi and are built
and tested together against the Raspberry Pi kernels 6.12 and 6.18.

| Directory | Driver | Hardware | Overlay | Status |
|-----------|--------|----------|---------|--------|
| [`ads1256/`](ads1256/README.md) | `ads1256.ko` (our own) | TI ADS1255/ADS1256, Waveshare High-Precision AD/DA | `ads1256-waveshare` | prototype, not yet run on hardware |
| [`ti-ads1262/`](ti-ads1262/README.md) | `ti-ads1262.ko` (mainline backport) | TI ADS1262/ADS1263, Waveshare High-Precision AD HAT | `ads1263-waveshare` | prototype, not yet run on hardware |

This repository was called `kernel-module-ads1256` until 2027-01-01; GitHub redirects the
old name. `ti-ads1262/` was moved here from the station software repository.

## Build

Everything at once, on the Pi (Raspberry Pi OS, 64-bit):

```sh
sudo apt install linux-headers-$(uname -r) device-tree-compiler
make                 # all modules
make dtbo            # all overlays
sudo make install    # modules to /lib/modules/.../updates, overlays to /boot/firmware/overlays
sudo depmod -a
```

Cross build against a prepared kernel tree:

```sh
make KDIR=/path/to/rpi-linux ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
```

Each directory also builds on its own (`make -C ti-ads1262`), see its README.

The overlays are only enabled by a `dtoverlay=` line in `config.txt`, so installing
all of them does no harm; only one overlay per SPI bus and chip select may be active.

## Yocto

`meta-geophone` has one recipe, `geophone-kernel-modules`, that builds this repository
with `module.bbclass` and installs the modules and the overlays. It provides the
packages `kernel-module-ads1256` and `kernel-module-ti-ads1262`.

## Layout and adding a driver

```
Kbuild                 obj-m += <driver>/ for every driver
Makefile               modules, modules_install, dtbo, install for all drivers
<driver>/Kbuild        the driver's objects and flags
<driver>/Makefile      builds that driver alone
<driver>/*-overlay.dts overlay, built to <name>.dtbo
<driver>/README.md     what it does, how to test it
```

To add a driver (for example the ADS1283 of the Geophone ADC HAT): create the
directory, add it to the top-level `Kbuild`, add its overlay to `DTBOS` in the
top-level `Makefile` and to the overlay check in `.github/workflows/build.yml`, and add
it to the table above. Keep comments and documentation in English.

## CI

`.github/workflows/build.yml` builds all modules against `rpi-6.12.y`, `rpi-6.18.y` and
mainline `master` (the mainline leg may fail without blocking) with `W=1`, sparse and
`-Werror`, then applies every overlay to the Pi 4 device tree with the kernel's own
`fdtoverlay` (the one in Ubuntu 24.04, dtc 1.7.0, wrongly rejects the ADS1263 overlay
with `FDT_ERR_NOTFOUND`).

## License

GPL-2.0, see [`LICENSE`](LICENSE). `ti-ads1262` is GPL-2.0-or-later, as upstream.
