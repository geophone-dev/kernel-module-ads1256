#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Capture samples from the ads1256 IIO driver into a CSV file.

Example:
    sudo tools/ads1256-capture.py --channels voltage0-voltage1 \
        --rate 1000 --seconds 10 > out.csv

--scale takes one value from in_voltage_scale_available (it selects the PGA).

Columns: timestamp_ns, then one column per channel in millivolts.
Only the Python standard library is needed.
"""
import argparse
import glob
import os
import struct
import sys


def find_device(name):
    for dev in sorted(glob.glob("/sys/bus/iio/devices/iio:device*")):
        with open(os.path.join(dev, "name")) as f:
            if f.read().strip() == name:
                return dev
    sys.exit(f"no IIO device named {name!r}; is the overlay loaded?")


def write(path, value):
    with open(path, "w") as f:
        f.write(str(value))


def read(path):
    with open(path) as f:
        return f.read().strip()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--device", default="ads1256")
    ap.add_argument("--channels", default="voltage0-voltage1",
                    help="comma separated, e.g. voltage0,voltage2-voltage3")
    ap.add_argument("--rate", help="data rate in SPS, e.g. 1000 or 2.5")
    ap.add_argument("--scale", help="one of in_voltage_scale_available (sets the PGA)")
    ap.add_argument("--seconds", type=float, default=10.0)
    ap.add_argument("--buffer-length", type=int, default=4096)
    args = ap.parse_args()

    dev = find_device(args.device)
    devnum = dev.rsplit("device", 1)[1]
    scan = os.path.join(dev, "scan_elements")
    buf = os.path.join(dev, "buffer")

    if os.path.exists(os.path.join(buf, "enable")) and read(os.path.join(buf, "enable")) == "1":
        write(os.path.join(buf, "enable"), 0)

    if args.rate:
        write(os.path.join(dev, "sampling_frequency"), args.rate)
    if args.scale:
        write(os.path.join(dev, "in_voltage_scale"), args.scale)
    scale = float(read(os.path.join(dev, "in_voltage_scale")))
    rate = float(read(os.path.join(dev, "sampling_frequency")))

    wanted = [c.strip() for c in args.channels.split(",") if c.strip()]
    for en in glob.glob(os.path.join(scan, "*_en")):
        write(en, 0)
    chans = []
    for c in wanted:
        base = os.path.join(scan, f"in_{c}")
        if not os.path.exists(base + "_en"):
            sys.exit(f"unknown channel {c}")
        write(base + "_en", 1)
        chans.append((int(read(base + "_index")), c))
    write(os.path.join(scan, "in_timestamp_en"), 1)
    chans.sort()

    # s32 per channel, then an 8-byte aligned s64 timestamp.
    n = len(chans)
    pad = (8 - (4 * n) % 8) % 8
    fmt = "=" + "i" * n + "x" * pad + "q"
    size = struct.calcsize(fmt)

    trig = read(os.path.join(dev, "trigger", "current_trigger"))
    if not trig:
        write(os.path.join(dev, "trigger", "current_trigger"), f"{args.device}-dev{devnum}")
    write(os.path.join(buf, "length"), args.buffer_length)
    write(os.path.join(buf, "enable"), 1)

    print("timestamp_ns," + ",".join(c for _, c in chans))
    print(f"# rate {rate} SPS, scale {scale} mV/LSB, {n} channel(s)", file=sys.stderr)
    want = None
    got = 0
    try:
        with open(f"/dev/iio:device{devnum}", "rb", buffering=0) as f:
            pending = b""
            first_ts = None
            while True:
                chunk = f.read(size * 256)
                if not chunk:
                    print("# device went away", file=sys.stderr)
                    return
                pending += chunk
                while len(pending) >= size:
                    rec = struct.unpack(fmt, pending[:size])
                    pending = pending[size:]
                    ts = rec[-1]
                    if first_ts is None:
                        first_ts = ts
                        want = first_ts + int(args.seconds * 1e9)
                    if ts > want:
                        raise StopIteration
                    print(str(ts) + "," + ",".join(f"{v * scale:.6f}" for v in rec[:-1]))
                    got += 1
    except (StopIteration, KeyboardInterrupt):
        pass
    finally:
        try:
            write(os.path.join(buf, "enable"), 0)
        except OSError:
            pass
    print(f"# {got} scans", file=sys.stderr)


if __name__ == "__main__":
    main()
