# ti-ads1262: ADS1262/ADS1263 IIO driver, out of tree

The Linux IIO driver for TI ADS1262/ADS1263 by Kurt Borja, taken from mainline
(`drivers/iio/adc/ti-ads1262.c` in torvalds/linux `master`, merged for 7.5 from the
"iio: adc: Add TI ADS126X ADC family support" series, v5 of 2026-10-10), built as an
out-of-tree module for the Raspberry Pi kernels 6.12 and 6.18, plus a device tree overlay
for the Waveshare High-Precision AD HAT. The Geophone station daemon (`geod --adc iio`)
reads it through sysfs and `/dev/iio:deviceN`.

Upstream copy: git blob `58a8eacc6ef5db2426ef90931c24552784929345`
(sha256 `c0ba69d99b12903dc81dbd2f4065aeb4018ac271fbd0258d0cd34fe8dbd12411`), fetched 2027-01-01.
License GPL-2.0-or-later, as upstream.

## What differs from upstream

Every change in `ti-ads1262.c` is marked in a comment:

- `BACKPORT`: builds on 6.12/6.18. `compat.h` (force-included by `Kbuild`) supplies the
  7.x helpers the driver uses (`IIO_DEV_ACQUIRE_DIRECT_MODE`, `__counted_by_ptr`,
  `iio_push_to_buffers_with_ts`, named child-node helpers, `IIO_DECLARE_BUFFER_WITH_TS`);
  each shim is off when the kernel has the feature. Two things could not be shimmed:
  `iio_scan_type.format` is `.sign` before 7.5 (same `'s'`/`'u'` values), and the
  64-bit decimal value type `IIO_VAL_DECIMAL64_PICO` does not exist, so on older kernels
  `scale` and `scale_available` are printed with 9 decimals (`IIO_VAL_INT_PLUS_NANO`):
  at PGA 32 that is `0.000000036` mV, two significant digits. The driver still uses
  the exact table for its own maths. Programs should not take the scale from sysfs on
  these kernels; `geod` does not use it (one count = 5 V / 2³² / gain).
- `GEOPHONE`: `ti,ads1263` and `ads1263` in the match tables, so udev autoloads the
  module for the binding's `"ti,ads1263", "ti,ads1262"` compatible (the modalias comes
  from the first entry).
- `GEOPHONE`: a `filter_type` attribute per channel (`sinc1`, `sinc2`, `sinc3`, `sinc4`,
  `fir`). Mainline only programs the FIR filter, which runs at 2.5 to 20 SPS; geophones
  at 100 or 250 Hz per channel need sinc4 at 2400 or 7200 SPS. With a sinc filter every
  data rate up to 38400 SPS is offered in `sampling_frequency_available`. `sinc2` and
  `fir` are not in the IIO ABI's list of filter names. The list is shared:
  `in_voltage-voltage_filter_type_available`. Worth proposing upstream.

Not supported by this driver version (upstream `REVISIT`): ADC2 of the ADS1263,
DOUT/DRDY instead of a DRDY pin, and the status byte/checksum (a chip reset during a
run is not detected by the driver; geod sees it only as wrong data).

## How it samples several channels

With the driver's own DRDY trigger only one channel can be buffered (continuous
conversions). For Z, N and E geod uses an hrtimer trigger at the sample rate: on each
trigger the driver, in its IRQ thread, selects each pair, starts one pulse-mode conversion,
waits for DRDY and clocks the previous result out while writing the next mux setting
(`ads1262_fill_buffer_mult`). The scan carries the trigger time.

## Build

These commands, run in this directory, build only this driver; `make` at the top of the
repository builds every driver. On the Pi (Raspberry Pi OS, 64-bit):

```sh
sudo apt install linux-headers-$(uname -r) device-tree-compiler
make
sudo make install          # module to /lib/modules/.../updates, overlay to /boot/firmware/overlays
sudo depmod -a
```

The Geophone Pi setup script (`setup-pi.sh iio`) does this. Cross build:

```sh
make KDIR=/path/to/rpi-linux ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
```

CI (`.github/workflows/build.yml`) builds the module against `rpi-6.12.y`, `rpi-6.18.y`
and mainline `master` with `W=1 -Werror`, and applies the overlay to the Pi 4 tree. It has not yet run on a Pi with the HAT.

## Overlay

`ads1263-waveshare-overlay.dts`: SPI0 mode 1 at 4 MHz, chip select GPIO22, DRDY GPIO17
(falling edge), RESET GPIO18, fixed 5 V AVDD and 3.3 V DVDD, VBIAS on, channels
`in_voltage0-voltage1` (Z), `in_voltage2-voltage3` (N), `in_voltage4-voltage5` (E),
internal 2.5 V reference. It disables spidev0.0 and spidev0.1, so the spidev backend
(`geod --adc ads1263`) and this driver cannot be used at the same boot. Parameters:
`speed`, `drdy_pin`, `reset_pin`, `cs_pin`.

## When the Pi kernel catches up

Once the Raspberry Pi kernel has the driver (7.5 or later), the mainline module can be
used with the same overlay, but it is FIR-only until a filter choice lands upstream;
`geod --adc iio` refuses a driver without `filter_type`.
