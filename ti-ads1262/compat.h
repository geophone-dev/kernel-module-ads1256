/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Backport shims so that the mainline ti-ads1262 driver (Linux 7.5 merge
 * window) builds as an out-of-tree module against Raspberry Pi kernels
 * 6.12 and 6.18. Force-included by Kbuild before the driver source.
 * Every shim is only active when the running kernel lacks the feature,
 * so on a kernel that already has it this file is a no-op.
 */
#ifndef ADS1262_BACKPORT_COMPAT_H
#define ADS1262_BACKPORT_COMPAT_H

#include <linux/version.h>
#include <linux/compiler_types.h>
#include <linux/cleanup.h>
#include <linux/math64.h>
#include <linux/iio/iio.h>
#include <linux/iio/types.h>

/* 6.19+: __counted_by_ptr() for pointer members (bounds hint only). */
#ifndef __counted_by_ptr
#define __counted_by_ptr(member)
#endif

/*
 * 7.5: struct iio_scan_type.format replaced .sign. The old field takes the
 * same characters ('s'/'u'), so only the member name differs.
 */
#ifndef IIO_SCAN_FORMAT_SIGNED_INT
#define IIO_SCAN_FORMAT_SIGNED_INT	's'
#define ADS1262_SCAN_FORMAT		sign
#else
#define ADS1262_SCAN_FORMAT		format
#endif

/*
 * 7.5: scoped direct-mode claim. From 6.15 the un-annotated __ variants are
 * used: iio_device_claim_direct() carries sparse __acquire/__release markers,
 * and sparse cannot follow a release done by the CLASS() cleanup.
 */
#ifndef IIO_DEV_ACQUIRE_DIRECT_MODE
static inline struct iio_dev *ads1262_compat_claim(struct iio_dev *indio_dev)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
	return __iio_device_claim_direct(indio_dev) ? indio_dev : NULL;
#else
	return iio_device_claim_direct_mode(indio_dev) ? NULL : indio_dev;
#endif
}

static inline void ads1262_compat_release(struct iio_dev *indio_dev)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
	__iio_device_release_direct(indio_dev);
#else
	iio_device_release_direct_mode(indio_dev);
#endif
}

DEFINE_CLASS(ads1262_compat_claim, struct iio_dev *,
	     if (_T) ads1262_compat_release(_T),
	     ads1262_compat_claim(indio_dev), struct iio_dev *indio_dev)

#define IIO_DEV_ACQUIRE_DIRECT_MODE(dev, claim) \
	CLASS(ads1262_compat_claim, claim)(dev)
#define IIO_DEV_ACQUIRE_FAILED(claim)	(!(claim))
#endif

/*
 * 7.5: 64-bit decimal values (IIO_VAL_DECIMAL64_PICO). Older IIO cores can
 * only print 9 decimals, so scales are reported as IIO_VAL_INT_PLUS_NANO.
 * The driver keeps the exact pico table for its own maths (offsets).
 */
#ifndef IIO_VAL_DECIMAL64_PICO
#define ADS1262_COMPAT_NANO_SCALE	1

static inline s64 iio_val_s64_compose(s32 val0, s32 val1)
{
	return (s64)(((u64)val1 << 32) | (u32)val0);
}

static inline void iio_val_s64_decompose(s64 dec64, s32 *val0, s32 *val1)
{
	*val0 = lower_32_bits(dec64);
	*val1 = upper_32_bits(dec64);
}

/* Positive pico value -> IIO_VAL_INT_PLUS_NANO pair, rounded. */
static inline void ads1262_compat_pico_to_nano(s64 pico, int *val, int *val2)
{
	u64 nano = div_u64((u64)pico + 500, 1000);
	u32 rem;

	*val = div_u64_rem(nano, 1000000000, &rem);
	*val2 = rem;
}
#endif

/* 6.16: buffer with room for an aligned timestamp. */
#ifndef IIO_DECLARE_BUFFER_WITH_TS
#include <linux/align.h>
#define IIO_DECLARE_BUFFER_WITH_TS(type, name, count)			\
	type name[ALIGN((count), sizeof(s64) / sizeof(type)) +		\
		  sizeof(s64) / sizeof(type)] __aligned(sizeof(s64))
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 15, 0)
#include <linux/iio/buffer.h>
#include <linux/property.h>

/* 6.15: length-checked push. */
static inline int ads1262_compat_push_with_ts(struct iio_dev *indio_dev,
					      void *data, size_t data_total_len,
					      s64 timestamp)
{
	if (unlikely(data_total_len < indio_dev->scan_bytes))
		return -ENOSPC;

	return iio_push_to_buffers_with_timestamp(indio_dev, data, timestamp);
}
#define iio_push_to_buffers_with_ts ads1262_compat_push_with_ts

/* 6.15: named child node helpers. */
#ifndef for_each_if
#define for_each_if(condition) if (!(condition)) {} else
#endif

#define device_for_each_named_child_node_scoped(dev, child, name)	\
	device_for_each_child_node_scoped(dev, child)			\
		for_each_if(fwnode_name_eq(child, name))

static inline unsigned int
device_get_named_child_node_count(const struct device *dev, const char *name)
{
	struct fwnode_handle *child;
	unsigned int count = 0;

	device_for_each_child_node(dev, child)
		if (fwnode_name_eq(child, name))
			count++;

	return count;
}
#endif

#endif /* ADS1262_BACKPORT_COMPAT_H */
