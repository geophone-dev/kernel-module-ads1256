// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Texas Instruments ADS1255/ADS1256 24-bit delta-sigma ADC, IIO driver.
 *
 * Copyright (C) 2021-2027 Mikhail Tcukerman
 *
 * Datasheet: https://www.ti.com/lit/ds/symlink/ads1256.pdf (SBAS288K)
 *
 * The converter runs from an external 7.68 MHz clock (fCLKIN). All SPI
 * timings below assume that clock, which is what every known board uses
 * (Waveshare High-Precision AD/DA, the original TI EVM).
 *
 * Operation:
 *  - While idle the ADC is kept in STANDBY so DRDY stays quiet.
 *  - A direct read selects the input, sends SYNC + WAKEUP, waits for DRDY
 *    (interrupt), reads the result with RDATA and goes back to STANDBY.
 *  - Buffered capture uses the device's own DRDY trigger. With one channel
 *    enabled the ADC converts continuously and each DRDY gives one sample
 *    at the programmed data rate. With several channels enabled the driver
 *    cycles the input multiplexer as described in the datasheet section
 *    "Cycling through the inputs": after each DRDY it writes the next MUX
 *    value, sends SYNC + WAKEUP and then reads the previous result. The
 *    effective per-scan rate is therefore lower than the data rate
 *    (datasheet table 14).
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <linux/version.h>

#include <linux/iio/buffer.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/iio/trigger.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>

/* Commands (datasheet table 24) */
#define ADS1256_CMD_WAKEUP	0x00
#define ADS1256_CMD_RDATA	0x01
#define ADS1256_CMD_SDATAC	0x0f
#define ADS1256_CMD_RREG	0x10
#define ADS1256_CMD_WREG	0x50
#define ADS1256_CMD_SELFCAL	0xf0
#define ADS1256_CMD_SYNC	0xfc
#define ADS1256_CMD_STANDBY	0xfd
#define ADS1256_CMD_RESET	0xfe

/* Registers (datasheet table 23) */
#define ADS1256_REG_STATUS	0x00
#define ADS1256_REG_MUX		0x01
#define ADS1256_REG_ADCON	0x02
#define ADS1256_REG_DRATE	0x03
#define ADS1256_REG_IO		0x04

#define ADS1256_STATUS_ID	GENMASK(7, 4)
#define ADS1256_STATUS_ORDER	BIT(3)
#define ADS1256_STATUS_ACAL	BIT(2)
#define ADS1256_STATUS_BUFEN	BIT(1)
#define ADS1256_STATUS_DRDY	BIT(0)

#define ADS1256_ADCON_CLK	GENMASK(6, 5)
#define ADS1256_ADCON_SDCS	GENMASK(4, 3)
#define ADS1256_ADCON_PGA	GENMASK(2, 0)

#define ADS1256_AINCOM		8
/* Constant expression, usable in static initialisers. */
#define ADS1256_MUX(p, n)	(((p) << 4) | (n))

#define ADS1256_ID		3

/*
 * Timings for fCLKIN = 7.68 MHz (tCLKIN = 130.2 ns):
 *  t6  = 50 tCLKIN = 6.5 us, from the last command bit to the first data bit
 *        of RDATA/RREG.
 *  t11 = 24 tCLKIN = 3.1 us after SYNC, 4 tCLKIN after RREG/WREG/RDATA.
 */
#define ADS1256_T6_US		7
#define ADS1256_T11_SYNC_US	4
#define ADS1256_T11_US		1

#define ADS1256_RESET_US	5000
#define ADS1256_PDWN_WAKE_MS	30	/* oscillator start-up after PDWN */

/* Time to clock out RDATA (8 bits + t6 + 24 bits at ~1.9 MHz) plus margin. */
#define ADS1256_RDATA_NS	30000
#define ADS1256_CAL_TIMEOUT_MS	3000

#define ADS1256_MAX_CHANNELS	12

/* Data rates in mHz with their DRATE codes (datasheet table 18) */
static const struct {
	unsigned int mhz;
	u8 code;
} ads1256_rates[] = {
	{ 30000000, 0xf0 }, { 15000000, 0xe0 }, { 7500000, 0xd0 },
	{ 3750000, 0xc0 },  { 2000000, 0xb0 },  { 1000000, 0xa1 },
	{ 500000, 0x92 },   { 100000, 0x82 },   { 60000, 0x72 },
	{ 50000, 0x63 },    { 30000, 0x53 },    { 25000, 0x43 },
	{ 15000, 0x33 },    { 10000, 0x23 },    { 5000, 0x13 },
	{ 2500, 0x03 },
};

#define ADS1256_DEFAULT_RATE_IDX	7	/* 100 SPS */
#define ADS1256_NUM_PGA			7	/* 1, 2, 4 ... 64 */

struct ads1256_chip_info {
	const char *name;
	const struct iio_chan_spec *channels;
	unsigned int num_channels;
};

struct ads1256_state {
	struct spi_device *spi;
	const struct ads1256_chip_info *info;
	struct iio_trigger *trig;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *pdwn_gpio;
	struct completion drdy;
	/* Serialises SPI access and the cached configuration below. */
	struct mutex lock;

	int vref_uv;
	unsigned int rate_idx;
	unsigned int pga;		/* log2 of the gain, 0..6 */
	bool buffer_en;			/* input buffer (STATUS.BUFEN) */
	bool capturing;			/* triggered buffer is running */

	/* Multiplexer cycling state for buffered capture. */
	u8 scan_mux[ADS1256_MAX_CHANNELS];
	unsigned int scan_len;
	unsigned int scan_pos;
	s64 scan_ts;
	s64 last_ts;
	s64 period_ns;
	u32 dropped;			/* lost samples, see debugfs */
	int scale_avail[ADS1256_NUM_PGA][2];

	struct {
		s32 data[ADS1256_MAX_CHANNELS];
		aligned_s64 ts;
	} scan;

	u8 tx[8] __aligned(IIO_DMA_MINALIGN);
	u8 rx[4];
};

/*
 * Before 6.15 the claim helper returned an int and was called
 * iio_device_claim_direct_mode().
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 15, 0)
static inline bool ads1256_claim_direct(struct iio_dev *indio_dev)
{
	return iio_device_claim_direct_mode(indio_dev) == 0;
}

static inline void ads1256_release_direct(struct iio_dev *indio_dev)
{
	iio_device_release_direct_mode(indio_dev);
}
#else
#define ads1256_claim_direct(d)		iio_device_claim_direct(d)
#define ads1256_release_direct(d)	iio_device_release_direct(d)
#endif

static int ads1256_cmd(struct ads1256_state *st, u8 cmd, unsigned int delay_us)
{
	struct spi_transfer xfer = {
		.tx_buf = st->tx,
		.len = 1,
		.delay = { .value = delay_us, .unit = SPI_DELAY_UNIT_USECS },
	};

	st->tx[0] = cmd;
	return spi_sync_transfer(st->spi, &xfer, 1);
}

/*
 * Clocking data while CS is low interrupts standby, and it is not known
 * whether the first byte is then decoded. So every access that may start
 * from standby begins with WAKEUP, which is harmless when already awake.
 */
static int ads1256_wake(struct ads1256_state *st)
{
	return ads1256_cmd(st, ADS1256_CMD_WAKEUP, ADS1256_T11_SYNC_US);
}

/* Stop converting so DRDY stays quiet: WAKEUP, then STANDBY. */
static int ads1256_standby(struct ads1256_state *st)
{
	return ads1256_wake(st) ?:
	       ads1256_cmd(st, ADS1256_CMD_STANDBY, ADS1256_T11_US);
}

static int ads1256_write_reg(struct ads1256_state *st, u8 reg, u8 val)
{
	struct spi_transfer xfer = {
		.tx_buf = st->tx,
		.len = 3,
		.delay = { .value = ADS1256_T11_US, .unit = SPI_DELAY_UNIT_USECS },
	};

	st->tx[0] = ADS1256_CMD_WREG | reg;
	st->tx[1] = 0;		/* number of registers - 1 */
	st->tx[2] = val;
	return spi_sync_transfer(st->spi, &xfer, 1);
}

static int ads1256_read_reg(struct ads1256_state *st, u8 reg, u8 *val)
{
	struct spi_transfer xfer[] = {
		{
			.tx_buf = st->tx,
			.len = 2,
			.delay = { .value = ADS1256_T6_US,
				   .unit = SPI_DELAY_UNIT_USECS },
		}, {
			.rx_buf = st->rx,
			.len = 1,
			.delay = { .value = ADS1256_T11_US,
				   .unit = SPI_DELAY_UNIT_USECS },
		},
	};
	int ret;

	st->tx[0] = ADS1256_CMD_RREG | reg;
	st->tx[1] = 0;
	ret = spi_sync_transfer(st->spi, xfer, ARRAY_SIZE(xfer));
	if (ret)
		return ret;

	*val = st->rx[0];
	return 0;
}

/* Read the last conversion result with RDATA. */
static int ads1256_read_data(struct ads1256_state *st, s32 *val)
{
	struct spi_transfer xfer[] = {
		{
			.tx_buf = st->tx,
			.len = 1,
			.delay = { .value = ADS1256_T6_US,
				   .unit = SPI_DELAY_UNIT_USECS },
		}, {
			.rx_buf = st->rx,
			.len = 3,
			.delay = { .value = ADS1256_T11_US,
				   .unit = SPI_DELAY_UNIT_USECS },
		},
	};
	int ret;

	st->tx[0] = ADS1256_CMD_RDATA;
	ret = spi_sync_transfer(st->spi, xfer, ARRAY_SIZE(xfer));
	if (ret)
		return ret;

	*val = sign_extend32(get_unaligned_be24(st->rx), 23);
	return 0;
}

/*
 * Bring the ADC to a known halted state: WAKEUP, optionally WREG MUX, SYNC.
 *
 * The leading WAKEUP leaves standby (and is harmless when the ADC is
 * already running). SYNC then stops the conversion and holds DRDY high, so
 * no DRDY edge can arrive until the next WAKEUP. Callers re-arm the DRDY
 * completion after this and only then send WAKEUP, which makes any edge
 * seen afterwards belong to the new, fully settled conversion.
 *
 * Pass mux < 0 to keep the current input.
 */
static int ads1256_halt(struct ads1256_state *st, int mux)
{
	struct spi_transfer xfer[] = {
		{
			.tx_buf = &st->tx[0],
			.len = 1,
			.delay = { .value = ADS1256_T11_SYNC_US,
				   .unit = SPI_DELAY_UNIT_USECS },
		}, {
			.tx_buf = &st->tx[1],
			.len = 3,
			.delay = { .value = ADS1256_T11_US,
				   .unit = SPI_DELAY_UNIT_USECS },
		}, {
			.tx_buf = &st->tx[4],
			.len = 1,
			.delay = { .value = ADS1256_T11_SYNC_US,
				   .unit = SPI_DELAY_UNIT_USECS },
		},
	};
	unsigned int n = ARRAY_SIZE(xfer);

	st->tx[0] = ADS1256_CMD_WAKEUP;
	st->tx[1] = ADS1256_CMD_WREG | ADS1256_REG_MUX;
	st->tx[2] = 0;
	st->tx[3] = mux;
	st->tx[4] = ADS1256_CMD_SYNC;

	if (mux < 0) {
		xfer[1] = xfer[2];	/* skip WREG MUX */
		n = 2;
	}

	return spi_sync_transfer(st->spi, xfer, n);
}

/*
 * Select an input and restart the digital filter: WREG MUX, SYNC, WAKEUP.
 * The conversion for the new input is ready at the next falling DRDY edge.
 */
static int ads1256_select_and_sync(struct ads1256_state *st, u8 mux)
{
	struct spi_transfer xfer[] = {
		{
			.tx_buf = &st->tx[0],
			.len = 3,
			.delay = { .value = ADS1256_T11_US,
				   .unit = SPI_DELAY_UNIT_USECS },
		}, {
			.tx_buf = &st->tx[3],
			.len = 1,
			.delay = { .value = ADS1256_T11_SYNC_US,
				   .unit = SPI_DELAY_UNIT_USECS },
		}, {
			.tx_buf = &st->tx[4],
			.len = 1,
		},
	};

	st->tx[0] = ADS1256_CMD_WREG | ADS1256_REG_MUX;
	st->tx[1] = 0;
	st->tx[2] = mux;
	st->tx[3] = ADS1256_CMD_SYNC;
	st->tx[4] = ADS1256_CMD_WAKEUP;
	return spi_sync_transfer(st->spi, xfer, ARRAY_SIZE(xfer));
}

static unsigned long ads1256_settle_timeout(struct ads1256_state *st)
{
	/*
	 * The first result after SYNC needs up to about one data period plus
	 * the filter settling time (datasheet table 13: 400 ms at 2.5 SPS).
	 * Allow three periods and 100 ms of slack.
	 */
	unsigned int period_ms = DIV_ROUND_UP(1000 * 1000,
					      ads1256_rates[st->rate_idx].mhz);

	return msecs_to_jiffies(3 * period_ms + 100);
}

static int ads1256_wait_drdy(struct ads1256_state *st, unsigned long timeout)
{
	if (!wait_for_completion_timeout(&st->drdy, timeout))
		return -ETIMEDOUT;
	return 0;
}

/* Wake up, run a self calibration and go back to standby. */
static int ads1256_self_calibrate(struct ads1256_state *st)
{
	struct spi_transfer xfer[] = {
		{
			.tx_buf = &st->tx[0],
			.len = 1,
			.delay = { .value = ADS1256_T11_US,
				   .unit = SPI_DELAY_UNIT_USECS },
		}, {
			.tx_buf = &st->tx[1],
			.len = 1,
		},
	};
	int ret;

	ret = ads1256_halt(st, -1);
	if (ret)
		return ret;

	/*
	 * Conversions are stopped now. WAKEUP and SELFCAL go out back to back,
	 * far quicker than the first conversion after WAKEUP (>= 0.2 ms), so
	 * the only DRDY edge we see marks the end of calibration.
	 */
	reinit_completion(&st->drdy);
	st->tx[0] = ADS1256_CMD_WAKEUP;
	st->tx[1] = ADS1256_CMD_SELFCAL;
	ret = spi_sync_transfer(st->spi, xfer, ARRAY_SIZE(xfer));
	if (ret)
		return ret;

	ret = ads1256_wait_drdy(st, msecs_to_jiffies(ADS1256_CAL_TIMEOUT_MS));
	if (ret)
		dev_warn(&st->spi->dev, "self calibration timed out\n");

	return ads1256_standby(st) ?: ret;
}

static int ads1256_write_config(struct ads1256_state *st)
{
	u8 status = FIELD_PREP(ADS1256_STATUS_BUFEN, st->buffer_en);
	u8 adcon = FIELD_PREP(ADS1256_ADCON_CLK, 0) |	/* CLKOUT off */
		   FIELD_PREP(ADS1256_ADCON_SDCS, 0) |	/* sensor detect off */
		   FIELD_PREP(ADS1256_ADCON_PGA, st->pga);
	int ret;

	ret = ads1256_wake(st);
	if (ret)
		return ret;
	ret = ads1256_write_reg(st, ADS1256_REG_STATUS, status);
	if (ret)
		return ret;
	ret = ads1256_write_reg(st, ADS1256_REG_ADCON, adcon);
	if (ret)
		return ret;
	return ads1256_write_reg(st, ADS1256_REG_DRATE,
				 ads1256_rates[st->rate_idx].code);
}

static int ads1256_single_conversion(struct ads1256_state *st, u8 mux, s32 *val)
{
	int ret, ret2;

	ret = ads1256_halt(st, mux);
	if (ret)
		goto standby;

	reinit_completion(&st->drdy);
	ret = ads1256_cmd(st, ADS1256_CMD_WAKEUP, 0);
	if (ret)
		goto standby;

	ret = ads1256_wait_drdy(st, ads1256_settle_timeout(st));
	if (!ret)
		ret = ads1256_read_data(st, val);

standby:
	ret2 = ads1256_standby(st);
	return ret ?: ret2;
}

static irqreturn_t ads1256_drdy_irq(int irq, void *private)
{
	struct iio_dev *indio_dev = private;
	struct ads1256_state *st = iio_priv(indio_dev);

	if (READ_ONCE(st->capturing))
		iio_trigger_poll(st->trig);
	else
		complete(&st->drdy);

	return IRQ_HANDLED;
}

static irqreturn_t ads1256_trigger_handler(int irq, void *p)
{
	struct iio_poll_func *pf = p;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct ads1256_state *st = iio_priv(indio_dev);
	unsigned int pos;
	s32 val;
	int ret = 0;

	mutex_lock(&st->lock);

	/* A poll queued before predisable may still run afterwards. */
	if (!st->capturing)
		goto out;

	pos = st->scan_pos;

	if (st->scan_len == 1) {
		/*
		 * Continuous conversion: the output register is updated at the
		 * next DRDY, and a read that overlaps the update returns
		 * garbage. Drop the sample if there is no time left to read it,
		 * and count DRDY edges that were never serviced.
		 */
		/*
		 * Uses the IIO timestamp clock: with a *_coarse clock the
		 * check is meaningless, and a realtime clock step shows up as
		 * a jump in the dropped counter. Fine for a prototype.
		 */
		s64 now = iio_get_time_ns(indio_dev);

		if (st->last_ts &&
		    pf->timestamp - st->last_ts > st->period_ns * 3 / 2)
			st->dropped += div64_s64(pf->timestamp - st->last_ts +
						 st->period_ns / 2,
						 st->period_ns) - 1;
		st->last_ts = pf->timestamp;

		if (now - pf->timestamp + ADS1256_RDATA_NS > st->period_ns) {
			st->dropped++;
			goto out;
		}
	}

	/* The result that is ready now belongs to scan_mux[pos]. */
	if (pos == 0)
		st->scan_ts = pf->timestamp;

	if (st->scan_len > 1) {
		unsigned int next = (pos + 1) % st->scan_len;

		/*
		 * Switch the multiplexer first, then read the previous result:
		 * the output register keeps it until the next DRDY.
		 */
		ret = ads1256_select_and_sync(st, st->scan_mux[next]);
		if (ret)
			goto out;
	}

	ret = ads1256_read_data(st, &val);
	if (ret)
		goto out;

	st->scan.data[pos] = val;
	if (++pos == st->scan_len) {
		pos = 0;
		iio_push_to_buffers_with_timestamp(indio_dev, &st->scan,
						   st->scan_ts);
	}
	st->scan_pos = pos;

out:
	if (ret)
		dev_err_ratelimited(&st->spi->dev, "capture failed: %d\n", ret);
	mutex_unlock(&st->lock);
	iio_trigger_notify_done(indio_dev->trig);
	return IRQ_HANDLED;
}

static int ads1256_buffer_postenable(struct iio_dev *indio_dev)
{
	struct ads1256_state *st = iio_priv(indio_dev);
	unsigned int bit, n = 0;
	int ret;

	iio_for_each_active_channel(indio_dev, bit)
		st->scan_mux[n++] = indio_dev->channels[bit].address;

	mutex_lock(&st->lock);
	if (n == 1 && st->rate_idx == 0) {
		/*
		 * 30 kSPS leaves ~3 us to read each sample; practically all of
		 * them would be dropped. Needs RDATAC, not implemented yet.
		 */
		dev_err(&st->spi->dev,
			"single-channel buffer at 30 kSPS is not supported\n");
		ret = -EINVAL;
		goto unlock;
	}
	st->scan_len = n;
	st->scan_pos = 0;
	st->last_ts = 0;
	st->period_ns = div_u64(1000000000000ULL,
				ads1256_rates[st->rate_idx].mhz);

	ret = ads1256_halt(st, st->scan_mux[0]);
	if (ret)
		goto unlock;

	/* No DRDY edge can come before the WAKEUP below. */
	WRITE_ONCE(st->capturing, true);
	ret = ads1256_cmd(st, ADS1256_CMD_WAKEUP, 0);
	if (ret)
		WRITE_ONCE(st->capturing, false);
unlock:
	mutex_unlock(&st->lock);

	return ret;
}

static int ads1256_buffer_predisable(struct iio_dev *indio_dev)
{
	struct ads1256_state *st = iio_priv(indio_dev);

	/* Stop the handler from touching the chip; postdisable parks it. */
	mutex_lock(&st->lock);
	WRITE_ONCE(st->capturing, false);
	mutex_unlock(&st->lock);

	return 0;
}

/*
 * The poll function is detached only after predisable, so a handler that
 * was already queued may have woken the ADC again. Put it back to standby.
 */
static int ads1256_buffer_postdisable(struct iio_dev *indio_dev)
{
	struct ads1256_state *st = iio_priv(indio_dev);
	int ret;

	mutex_lock(&st->lock);
	ret = ads1256_standby(st);
	mutex_unlock(&st->lock);

	return ret;
}

static const struct iio_buffer_setup_ops ads1256_buffer_ops = {
	.postenable = ads1256_buffer_postenable,
	.predisable = ads1256_buffer_predisable,
	.postdisable = ads1256_buffer_postdisable,
};

static const struct iio_trigger_ops ads1256_trigger_ops = {
	.validate_device = iio_trigger_validate_own_device,
};

static int ads1256_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct ads1256_state *st = iio_priv(indio_dev);
	s32 raw;
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (!ads1256_claim_direct(indio_dev))
			return -EBUSY;
		mutex_lock(&st->lock);
		ret = ads1256_single_conversion(st, chan->address, &raw);
		mutex_unlock(&st->lock);
		ads1256_release_direct(indio_dev);
		if (ret)
			return ret;
		*val = raw;
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		mutex_lock(&st->lock);
		*val = st->scale_avail[st->pga][0];
		*val2 = st->scale_avail[st->pga][1];
		mutex_unlock(&st->lock);
		return IIO_VAL_INT_PLUS_NANO;

	case IIO_CHAN_INFO_SAMP_FREQ:
		mutex_lock(&st->lock);
		*val = ads1256_rates[st->rate_idx].mhz / 1000;
		*val2 = (ads1256_rates[st->rate_idx].mhz % 1000) * 1000;
		mutex_unlock(&st->lock);
		return IIO_VAL_INT_PLUS_MICRO;

	default:
		return -EINVAL;
	}
}

static int ads1256_write_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan,
			     int val, int val2, long mask)
{
	struct ads1256_state *st = iio_priv(indio_dev);
	unsigned int i, old_idx, old_pga;
	int ret = -EINVAL;

	if (!ads1256_claim_direct(indio_dev))
		return -EBUSY;
	mutex_lock(&st->lock);
	old_idx = st->rate_idx;
	old_pga = st->pga;

	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		for (i = 0; i < ADS1256_NUM_PGA; i++) {
			if (val == st->scale_avail[i][0] &&
			    val2 == st->scale_avail[i][1]) {
				st->pga = i;
				ret = 0;
				break;
			}
		}
		break;

	case IIO_CHAN_INFO_SAMP_FREQ: {
		u64 mhz = (u64)val * 1000 + val2 / 1000;

		if (val < 0 || val2 < 0)
			break;
		for (i = 0; i < ARRAY_SIZE(ads1256_rates); i++) {
			if (mhz == ads1256_rates[i].mhz) {
				st->rate_idx = i;
				ret = 0;
				break;
			}
		}
		break;
	}
	}

	if (!ret) {
		ret = ads1256_write_config(st);
		if (!ret)
			ret = ads1256_self_calibrate(st);
		if (ret) {
			/* Best effort: put the chip back to the old settings. */
			st->rate_idx = old_idx;
			st->pga = old_pga;
			if (!ads1256_write_config(st))
				ads1256_self_calibrate(st);
		}
	}

	mutex_unlock(&st->lock);
	ads1256_release_direct(indio_dev);
	return ret;
}

static int ads1256_write_raw_get_fmt(struct iio_dev *indio_dev,
				     struct iio_chan_spec const *chan,
				     long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		return IIO_VAL_INT_PLUS_NANO;
	default:
		return IIO_VAL_INT_PLUS_MICRO;
	}
}

/* Same order as ads1256_rates[], in Hz as integer + micro. */
static const int ads1256_samp_freq_avail[] = {
	30000, 0, 15000, 0, 7500, 0, 3750, 0, 2000, 0, 1000, 0, 500, 0,
	100, 0, 60, 0, 50, 0, 30, 0, 25, 0, 15, 0, 10, 0, 5, 0, 2, 500000,
};
static_assert(ARRAY_SIZE(ads1256_samp_freq_avail) ==
	      2 * ARRAY_SIZE(ads1256_rates));

static int ads1256_read_avail(struct iio_dev *indio_dev,
			      struct iio_chan_spec const *chan,
			      const int **vals, int *type, int *length,
			      long mask)
{
	struct ads1256_state *st = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		*vals = (const int *)st->scale_avail;
		*type = IIO_VAL_INT_PLUS_NANO;
		*length = ADS1256_NUM_PGA * 2;
		return IIO_AVAIL_LIST;
	case IIO_CHAN_INFO_SAMP_FREQ:
		*vals = ads1256_samp_freq_avail;
		*type = IIO_VAL_INT_PLUS_MICRO;
		*length = ARRAY_SIZE(ads1256_samp_freq_avail);
		return IIO_AVAIL_LIST;
	default:
		return -EINVAL;
	}
}

static int ads1256_debugfs_reg_access(struct iio_dev *indio_dev,
				      unsigned int reg, unsigned int writeval,
				      unsigned int *readval)
{
	struct ads1256_state *st = iio_priv(indio_dev);
	u8 val;
	int ret;

	if (reg > 0x0a)
		return -EINVAL;

	if (!ads1256_claim_direct(indio_dev))
		return -EBUSY;
	mutex_lock(&st->lock);
	ret = ads1256_wake(st);
	if (!ret && readval) {
		ret = ads1256_read_reg(st, reg, &val);
		if (!ret)
			*readval = val;
	} else if (!ret) {
		ret = ads1256_write_reg(st, reg, writeval);
	}
	/* Keep DRDY quiet while idle. */
	ret = ads1256_standby(st) ?: ret;
	mutex_unlock(&st->lock);
	ads1256_release_direct(indio_dev);

	return ret;
}

static const struct iio_info ads1256_info = {
	.read_raw = ads1256_read_raw,
	.write_raw = ads1256_write_raw,
	.write_raw_get_fmt = ads1256_write_raw_get_fmt,
	.read_avail = ads1256_read_avail,
	.debugfs_reg_access = ads1256_debugfs_reg_access,
	.validate_trigger = iio_validate_own_trigger,
};

#define ADS1256_CHAN_COMMON(_si)					\
	.type = IIO_VOLTAGE,						\
	.indexed = 1,							\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SCALE) |		\
				   BIT(IIO_CHAN_INFO_SAMP_FREQ),	\
	.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SCALE) |	\
					     BIT(IIO_CHAN_INFO_SAMP_FREQ), \
	.scan_index = (_si),						\
	.scan_type = {							\
		.sign = 's',						\
		.realbits = 24,						\
		.storagebits = 32,					\
		.endianness = IIO_CPU,					\
	}

/* AINx measured against AINCOM */
#define ADS1256_SINGLE(_si, _p) {					\
	ADS1256_CHAN_COMMON(_si),					\
	.channel = (_p),						\
	.address = ADS1256_MUX(_p, ADS1256_AINCOM),			\
}

/* AINp - AINn */
#define ADS1256_DIFF(_si, _p, _n) {					\
	ADS1256_CHAN_COMMON(_si),					\
	.differential = 1,						\
	.channel = (_p),						\
	.channel2 = (_n),						\
	.address = ADS1256_MUX(_p, _n),					\
}

static const struct iio_chan_spec ads1256_channels[] = {
	ADS1256_SINGLE(0, 0), ADS1256_SINGLE(1, 1),
	ADS1256_SINGLE(2, 2), ADS1256_SINGLE(3, 3),
	ADS1256_SINGLE(4, 4), ADS1256_SINGLE(5, 5),
	ADS1256_SINGLE(6, 6), ADS1256_SINGLE(7, 7),
	ADS1256_DIFF(8, 0, 1), ADS1256_DIFF(9, 2, 3),
	ADS1256_DIFF(10, 4, 5), ADS1256_DIFF(11, 6, 7),
	IIO_CHAN_SOFT_TIMESTAMP(12),
};

/* ADS1255 has only AIN0, AIN1 and AINCOM. */
static const struct iio_chan_spec ads1255_channels[] = {
	ADS1256_SINGLE(0, 0), ADS1256_SINGLE(1, 1),
	ADS1256_DIFF(2, 0, 1),
	IIO_CHAN_SOFT_TIMESTAMP(3),
};

static const struct ads1256_chip_info ads1255_info = {
	.name = "ads1255",
	.channels = ads1255_channels,
	.num_channels = ARRAY_SIZE(ads1255_channels),
};

static const struct ads1256_chip_info ads1256_chip = {
	.name = "ads1256",
	.channels = ads1256_channels,
	.num_channels = ARRAY_SIZE(ads1256_channels),
};

static void ads1256_init_scales(struct ads1256_state *st)
{
	unsigned int i;

	/*
	 * Full scale is +-2 Vref / PGA over 2^23 codes. IIO wants millivolts;
	 * computing in picovolts gives the mV value in integer + nano parts.
	 */
	for (i = 0; i < ADS1256_NUM_PGA; i++) {
		u64 pv = DIV_ROUND_CLOSEST_ULL((u64)st->vref_uv * 2 * 1000000,
					       1ULL << (23 + i));
		u32 rem;

		st->scale_avail[i][0] = div_u64_rem(pv, 1000000000, &rem);
		st->scale_avail[i][1] = rem;
	}
}

static int ads1256_reset(struct ads1256_state *st)
{
	if (st->reset_gpio) {
		gpiod_set_value_cansleep(st->reset_gpio, 1);
		fsleep(10);
		gpiod_set_value_cansleep(st->reset_gpio, 0);
	} else {
		int ret = ads1256_cmd(st, ADS1256_CMD_RESET, ADS1256_T11_US);

		if (ret)
			return ret;
	}
	fsleep(ADS1256_RESET_US);

	/* Leave read-data-continuous mode in case a user program left it on. */
	return ads1256_cmd(st, ADS1256_CMD_SDATAC, ADS1256_T11_US);
}

static int ads1256_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	static const char * const supplies[] = { "avdd", "dvdd" };
	struct iio_dev *indio_dev;
	struct ads1256_state *st;
	u8 status;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*st));
	if (!indio_dev)
		return -ENOMEM;

	st = iio_priv(indio_dev);
	st->spi = spi;
	st->info = spi_get_device_match_data(spi);
	if (!st->info)
		return -ENODEV;
	mutex_init(&st->lock);
	init_completion(&st->drdy);

	if (!spi->irq)
		return dev_err_probe(dev, -EINVAL, "DRDY interrupt is required\n");

	ret = devm_regulator_bulk_get_enable(dev, ARRAY_SIZE(supplies),
					     supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable supplies\n");

	ret = devm_regulator_get_enable_read_voltage(dev, "vref");
	if (ret == -ENODEV)
		ret = 2500000;	/* REF5025 on the common boards */
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to read vref\n");
	st->vref_uv = ret;

	st->pdwn_gpio = devm_gpiod_get_optional(dev, "powerdown",
						GPIOD_OUT_LOW);
	if (IS_ERR(st->pdwn_gpio))
		return dev_err_probe(dev, PTR_ERR(st->pdwn_gpio),
				     "failed to get powerdown gpio\n");

	if (st->pdwn_gpio)
		msleep(ADS1256_PDWN_WAKE_MS);

	st->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(st->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(st->reset_gpio),
				     "failed to get reset gpio\n");

	st->buffer_en = device_property_read_bool(dev, "ti,input-buffer");
	st->rate_idx = ADS1256_DEFAULT_RATE_IDX;
	st->pga = 0;
	ads1256_init_scales(st);

	ret = ads1256_reset(st);
	if (ret)
		return dev_err_probe(dev, ret, "reset failed\n");

	ret = ads1256_read_reg(st, ADS1256_REG_STATUS, &status);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read STATUS\n");
	if (status == 0x00 || status == 0xff)
		return dev_err_probe(dev, -ENODEV,
				     "no ADC answers (STATUS 0x%02x), check CS and wiring\n",
				     status);
	if (FIELD_GET(ADS1256_STATUS_ID, status) != ADS1256_ID)
		dev_warn(dev, "unexpected chip id %lu (STATUS 0x%02x)\n",
			 FIELD_GET(ADS1256_STATUS_ID, status), status);

	ret = ads1256_write_config(st);
	if (ret)
		return dev_err_probe(dev, ret, "failed to configure\n");

	/* Keep DRDY quiet until somebody asks for data. */
	ret = ads1256_standby(st);
	if (ret)
		return ret;

	indio_dev->name = st->info->name;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = st->info->channels;
	indio_dev->num_channels = st->info->num_channels;
	indio_dev->info = &ads1256_info;

	st->trig = devm_iio_trigger_alloc(dev, "%s-dev%d", indio_dev->name,
					  iio_device_id(indio_dev));
	if (!st->trig)
		return -ENOMEM;
	st->trig->ops = &ads1256_trigger_ops;
	iio_trigger_set_drvdata(st->trig, indio_dev);

	ret = devm_iio_trigger_register(dev, st->trig);
	if (ret)
		return ret;

	/* Trigger type (falling edge) comes from the device tree. */
	ret = devm_request_irq(dev, spi->irq, ads1256_drdy_irq, 0,
			       indio_dev->name, indio_dev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request DRDY irq\n");

	ret = ads1256_self_calibrate(st);
	if (ret)
		return dev_err_probe(dev, ret, "self calibration failed\n");

	ret = devm_iio_triggered_buffer_setup(dev, indio_dev,
					      iio_pollfunc_store_time,
					      ads1256_trigger_handler,
					      &ads1256_buffer_ops);
	if (ret)
		return ret;

	/*
	 * Default trigger. Taken only now: the reference is dropped by the IIO
	 * core only once the triggered buffer mode is set up.
	 */
	indio_dev->trig = iio_trigger_get(st->trig);

	ret = devm_iio_device_register(dev, indio_dev);
	if (ret)
		return ret;

	debugfs_create_u32("dropped_samples", 0444,
			   iio_get_debugfs_dentry(indio_dev), &st->dropped);
	return 0;
}

static const struct of_device_id ads1256_of_match[] = {
	{ .compatible = "ti,ads1255", .data = &ads1255_info },
	{ .compatible = "ti,ads1256", .data = &ads1256_chip },
	{ }
};
MODULE_DEVICE_TABLE(of, ads1256_of_match);

static const struct spi_device_id ads1256_id[] = {
	{ "ads1255", (kernel_ulong_t)&ads1255_info },
	{ "ads1256", (kernel_ulong_t)&ads1256_chip },
	{ }
};
MODULE_DEVICE_TABLE(spi, ads1256_id);

static struct spi_driver ads1256_driver = {
	.driver = {
		.name = "ads1256",
		.of_match_table = ads1256_of_match,
	},
	.probe = ads1256_probe,
	.id_table = ads1256_id,
};
module_spi_driver(ads1256_driver);

MODULE_AUTHOR("Mikhail Tcukerman");
MODULE_DESCRIPTION("Texas Instruments ADS1255/ADS1256 ADC driver");
MODULE_LICENSE("GPL");
