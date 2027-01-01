# ads1256: ADS1255/ADS1256 IIO driver

Linux kernel IIO driver for the Texas Instruments **ADS1256** and **ADS1255** ADCs
(24 bit, up to 30 kSPS, SPI) and a device tree overlay for the
**Waveshare High-Precision AD/DA** board on a Raspberry Pi.

Status: prototype. Builds without warnings (W=1, sparse) for the Raspberry Pi kernels
6.12 and 6.18; the overlay applies to the Pi 4 device tree. Not yet tested on hardware.

## Features

- Channels: `in_voltage0_raw` … `in_voltage7_raw` (AINx against AINCOM) and the
  differential pairs `in_voltage0-voltage1_raw`, `2-3`, `4-5`, `6-7`.
  The ADS1255 has only AIN0, AIN1 and the pair 0-1.
- `in_voltage_scale` (mV per count) selects the PGA gain 1…64; the list is in
  `in_voltage_scale_available`. The reference is 2.5 V unless the DT has a `vref-supply`.
- `sampling_frequency` is the ADC data rate, 2.5…30000 SPS; the list is in
  `sampling_frequency_available`.
- Buffer (`/dev/iio:deviceN`) driven by the driver's own DRDY trigger `ads1256-devN`:
  one s32 per channel (24 significant bits, CPU byte order) and an s64 timestamp in
  nanoseconds, taken in the DRDY interrupt handler.
- After a change of PGA gain or data rate the driver runs a self-calibration (SELFCAL).
- When idle the ADC is in STANDBY and DRDY is quiet.
- `debugfs`: `/sys/kernel/debug/iio/iio:deviceN/direct_reg_access` for the registers.

### One channel and several channels

- **One channel in the buffer**: the ADC converts continuously; every DRDY is one
  sample at the selected rate.
- **Several channels**: the driver cycles the multiplexer as in the datasheet section
  "Cycling through the inputs" (after each DRDY: WREG MUX, SYNC, WAKEUP, RDATA). The
  overall switching rate is well below the data rate, see datasheet table 14 (at 30 kSPS
  about 4.4 kHz for all channels together, that is about 1.46 kHz per channel for three
  axes, minus driver latency). Channels are sampled one after another, not at the same
  time: for the three axes of a geophone the skew between axes equals the switching period.

### Prototype limitations

- The crystal is assumed to be 7.68 MHz (as on every known board): the t6/t11 delays and
  the maximum SPI clock of 1.92 MHz depend on it.
- Every sample is read with a separate SPI transaction from a kernel thread. On a Pi 4 I
  expect stable buffered operation up to roughly 2–7.5 kSPS. If a sample cannot be read
  before the next DRDY (reading during an update returns garbage), the driver drops it.
  Dropped and missed samples of one channel are counted in
  `/sys/kernel/debug/iio/iio:deviceN/dropped_samples` and show up as gaps in the
  timestamps. The driver refuses a one-channel buffer at 30 kSPS (EINVAL): only ~3 µs
  are left for the read, which needs the RDATAC mode, not implemented yet.
- The driver does not touch the SYNC/PDWN pin of the Waveshare board (judging by the old
  code, it is pulled up on the schematic). If on your board it goes to a GPIO without a
  pull-up, add `powerdown-gpios` to the overlay.
- The OFC/FSC calibration registers, the digital GPIOs and system calibration are not
  exposed in sysfs (they are reachable through debugfs).

## Build

The commands below run in this directory (`ads1256/`) and build only this driver;
`make` at the top of the repository builds every driver at once.

On the Raspberry Pi itself (Raspberry Pi OS, kernel headers needed):

```sh
sudo apt install linux-headers-rpi-v8 device-tree-compiler   # Pi 4, 64 bit (Pi 5: linux-headers-rpi-2712)
make
make dtbo
```

Cross build (ARCH/CROSS_COMPILE as for the kernel). You need a fully built tree of the
same kernel that runs on the Pi, or at least its `Module.symvers`: Pi kernels are built
with `CONFIG_MODVERSIONS`, and a module built against a tree after only
`make modules_prepare` will not load (CI does that only to check that it compiles):

```sh
make KDIR=/path/to/linux ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
```

In Yocto the `geophone-kernel-modules` recipe from `meta-geophone` builds the whole
repository with `module.bbclass`, see the [top-level README](../README.md).

## Connecting the Waveshare AD/DA

The board sits on the Pi header. Pins (from the Waveshare schematic and the old
`adc-reader`):

| Signal        | GPIO | Note                                  |
|---------------|------|---------------------------------------|
| ADS1256 CS    | 22   | spi0 cs0 via `cs-gpios`               |
| DAC8532 CS    | 23   | spi0 cs1, stays `/dev/spidev0.1`      |
| ADS1256 DRDY  | 17   | falling-edge interrupt                |
| ADS1256 RESET | 18   | active low                            |

```sh
sudo cp ads1256-waveshare.dtbo /boot/firmware/overlays/
echo 'dtoverlay=ads1256-waveshare' | sudo tee -a /boot/firmware/config.txt
sudo reboot
# after the reboot
sudo make modules_install && sudo depmod -a
sudo modprobe ads1256        # pulls in industrialio and triggered-buffer
dmesg | grep -i ads1256
```

Overlay parameters: `speed=<Hz>`, `drdy_pin=<gpio>`, `reset_pin=<gpio>`, `buffer`
(enable the ADC input buffer). Example: `dtoverlay=ads1256-waveshare,buffer`.

The overlay disables `spidev0.0` and moves the chip selects from GPIO8/GPIO7 to
GPIO22/GPIO23. Programs that talk to the ADC directly through `/dev/spidev0.0` or the
bcm2835 library (the old `adc-reader`) must not run with it.

## Quick check

```sh
D=$(grep -l ads1256 /sys/bus/iio/devices/iio:device*/name | xargs dirname)
cat $D/in_voltage_scale_available $D/sampling_frequency_available
echo 100 | sudo tee $D/sampling_frequency
cat $D/in_voltage0-voltage1_raw $D/in_voltage_scale   # mV = raw * scale

# 10 seconds of the pair AIN0-AIN1 at 1000 SPS to CSV (Python standard library only)
sudo tools/ads1256-capture.py --channels voltage0-voltage1 --rate 1000 --seconds 10 > geophone.csv
```

Unloading: `rmmod` says "in use" while the device is bound to the driver (the default
trigger holds a reference to the module). Unbind it first:
`echo spi0.0 | sudo tee /sys/bus/spi/drivers/ads1256/unbind`, then `sudo rmmod ads1256`.

The same with the kernel tools: `iio_generic_buffer -n ads1256 -t ads1256-dev0 -c 100 -a`.

## Files

- `ads1256.c`: the driver.
- `ads1256-waveshare-overlay.dts`: overlay for the Waveshare AD/DA.
- `bindings/ti,ads1256.yaml`: DT binding description (for a future upstream submission).
- `tools/ads1256-capture.py`: writes the buffer to CSV.

License GPL-2.0 (see [`LICENSE`](../LICENSE)).
