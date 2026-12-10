/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#ifndef __FLS_PPE_EVENT_H
#define __FLS_PPE_EVENT_H

#include <linux/types.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include "fls_sensor_manager.h"
#include "fls_stats.h"

/*
 * PPE FLS connection flags.
 * Bit values mirror SFE_FLS_CONNECTION_FLAG_* as conn->flags is shared
 * across acceleration engines (set once in fls_conn.c).
 */
#define PPE_FLS_CONNECTION_FLAG_DEF_DISABLE	0
#define PPE_FLS_CONNECTION_FLAG_DEF_ENABLE	(1 << 0)
#define PPE_FLS_CONNECTION_FLAG_DELAY_FINISHED	(1 << 1)
#define PPE_FLS_CONNECTION_FLAG_HWM_EXCEEDED	(1 << 2)

/*
 * fls_ppe_gbl_data
 *	FLS PPE global data structure
 */
struct fls_ppe_gbl_data {
	uint32_t xl_count_iter;		/* Iteration count for XL window */
	uint32_t xxl_count_iter;	/* Iteration count for XXL window */
	atomic_t fls_ppe_gbl_counters[FLS_PPE_GBL_COUNTERS_MAX];
	atomic_t fls_ppe_gbl_exception_counters[FLS_PPE_GBL_EXCEPTION_COUNTERS_MAX];
};

extern struct fls_ppe_gbl_data gbl_ppe_fls;

bool fls_ppe_event_init(void);
void fls_ppe_event_deinit(void);
#endif
