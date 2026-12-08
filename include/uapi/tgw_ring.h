/* SPDX-License-Identifier: MIT */
#ifndef _UAPI_TGW_RING_H
#define _UAPI_TGW_RING_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define TGW_DEVICE_NAME "tgw_ring"
#define TGW_CLASS_NAME  "tgw_ring"

/* Protocol status flags matching TGW1 wire specification */
#define TGW_FLAG_LOW_BATTERY (1U << 0)
#define TGW_FLAG_FAULT       (1U << 1)
#define TGW_FLAG_CALIBRATED  (1U << 2)

#define TGW_DEFAULT_RING_SIZE 64U
#define TGW_SIM_MIN_PERIOD_MS 10U
#define TGW_SIM_MAX_PERIOD_MS 10000U

/**
 * struct tgw_sample - Fixed-point kernel/userspace telemetry record (40 bytes).
 *
 * Kernel space avoids floating-point FPU/SSE context switches; userspace tools
 * convert millidegrees, milliamps, and milli-g into IEEE-754 floats for TGW1.
 */
struct tgw_sample {
	__u64 timestamp_ns; /* Monotonic ktime_get_ns() or userspace timestamp */
	__u32 device_uid;   /* 32-bit hardware node identifier */
	__u32 sequence;     /* Monotonic per-ring sequence number */
	__s32 temp_mc;      /* Temperature in millidegrees Celsius (e.g. 42500 = 42.5 C) */
	__s32 current_ma;   /* Current in milliamps (e.g. 3250 = 3.25 A) */
	__s32 vibration_mg; /* Vibration in milli-g (e.g. 350 = 0.35 g) */
	__u16 battery_mv;   /* Battery voltage in millivolts */
	__s16 rssi_dbm;     /* Radio RSSI in dBm */
	__u8 flags;         /* TGW_FLAG_* bitmask */
	__u8 reserved[7];   /* Explicit zero-padding to 40 bytes */
};

/**
 * struct tgw_ring_stats - Snapshot of ring buffer counters and simulator state (40 bytes).
 */
struct tgw_ring_stats {
	__u64 produced;
	__u64 consumed;
	__u64 dropped;
	__u32 depth;
	__u32 capacity;
	__u32 sim_enabled;
	__u32 sim_period_ms;
};

/**
 * struct tgw_sim_config - Kernel timer telemetry generator configuration (16 bytes).
 */
struct tgw_sim_config {
	__u32 enable;
	__u32 period_ms;
	__u32 device_uid;
	__u32 reserved;
};

#define TGW_IOC_MAGIC        'T'
#define TGW_IOC_GET_STATS    _IOR(TGW_IOC_MAGIC, 1, struct tgw_ring_stats)
#define TGW_IOC_RESET        _IO(TGW_IOC_MAGIC, 2)
#define TGW_IOC_SET_SIM      _IOW(TGW_IOC_MAGIC, 3, struct tgw_sim_config)
#define TGW_IOC_INJECT_FAULT _IO(TGW_IOC_MAGIC, 4)

#endif /* _UAPI_TGW_RING_H */
