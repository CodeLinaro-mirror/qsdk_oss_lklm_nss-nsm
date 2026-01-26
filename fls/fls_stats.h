/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#ifndef __FLS_STATS_H
#define __FLS_STATS_H

#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/atomic.h>

/*
 * Debugfs root directory for FLS
 */
extern struct dentry *fls_debug_root_dir;

enum fls_conn_counters {
	FLS_CONN_RFS_ENQUEUE_XXL = 0,
	FLS_CONN_RFS_ENQUEUE_XL,
	FLS_CONN_RFS_EVENT_TYPE_DEF,
	FLS_CONN_PER_CONN_DELAY_FINISHED,
	FLS_CONN_TIMER_INIT,
	FLS_CONN_TIMER_DELETE,
	FLS_CONN_COUNTERS_MAX
};

enum fls_conn_exception_counters {
	FLS_CONN_EXCEPTION_RFS_ENQUEUE_XXL_FAIL = 0,
	FLS_CONN_EXCEPTION_RFS_ENQUEUE_XL_FAIL,
	FLS_CONN_EXCEPTION_RFS_ENQUEUE_DEF_FAIL,
	FLS_CONN_SENSOR_HWM_EXCEEDED,
	FLS_CONN_SENSOR_MAX_EVENT_EXCEEDED,
	FLS_CONN_EXCEPTION_CANNOT_CREATE_EVENT_UNIDIR_FLOW,
	FLS_CONN_EXCEPTION_INVALID_FLAGS_WINDOW_TIMER_CALLBACK,
	FLS_CONN_EXCEPTION_DEFAULT_SENSOR_DISABLED,
	FLS_CONN_EXCEPTION_REINSPECT_SFE_ENABLE_FAIL,
	FLS_CONN_EXCEPTION_COUNTERS_MAX
};

enum fls_gbl_counters {
	FLS_GBL_ACTIVE_COUNT = 0,
	FLS_GBL_CREATE_REQUESTS,
	FLS_GBL_DELETE_REQUESTS,
	FLS_GBL_SFE_ACTIVE_COUNT,
#ifdef NSS_NSM_PPE_MODE
	FLS_GBL_PPE_ACTIVE_COUNT,
#endif
	FLS_GBL_COUNTERS_MAX
};

enum fls_gbl_exception_counters {
	FLS_GBL_EXCEPTION_MEM_ALLOC_FAIL = 0,
	FLS_GBL_EXCEPTION_MAX_CONN_LIMIT,
	FLS_GBL_EXCEPTION_CHANNEL_NOT_INIT,
	FLS_GBL_RFS_BUFF_FULL,
	FLS_GBL_RFS_EXCEPTION_NO_EVENT_PENDING,
	FLS_GBL_RFS_EXCEPTION_EVENT_QUEUE_FULL,
	FLS_GBL_EXCEPTION_REINSPECT_ECM_FLUSH_FAIL,
	FLS_GBL_EXCEPTION_COUNTERS_MAX
};

#ifdef NSS_NSM_PPE_MODE
/*
 * PPE event per-connection counters
 */
enum fls_ppe_conn_counters {
	FLS_PPE_CONN_PACKET_CB_INVOKED = 0,	/* Total stc_packet_cb invocations */
	FLS_PPE_CONN_FLOW_INIT,			/* Flow initialised on first CB */
	FLS_PPE_CONN_RT_DEF_EVENT_CREATED,	/* DEF events created via rt_samples */
	FLS_PPE_CONN_XL_EVENT_CREATED,		/* XL events created */
	FLS_PPE_CONN_XXL_EVENT_CREATED,		/* XXL events created */
	FLS_PPE_CONN_ZERO_PKT_CB,		/* CBs skipped: hardware reported 0 packets */
	FLS_PPE_CONN_SINGLE_PKT_CB,		/* CBs with 1 packet: IAT stats skipped */
	FLS_PPE_CONN_COUNTERS_MAX
};

/*
 * PPE event per-connection exception counters
 */
enum fls_ppe_conn_exception_counters {
	FLS_PPE_CONN_EXCEPTION_NULL_CMN = 0,		/* NULL cmn on stc_packet_cb entry */
	FLS_PPE_CONN_EXCEPTION_INVALID_RT_FLAGS,	/* Invalid rt_flags in rt_samples */
	FLS_PPE_CONN_EXCEPTION_INVALID_CMN_STATE,	/* NULL orig/reply in rt_samples */
	FLS_PPE_CONN_EXCEPTION_INVALID_WINDOW_CLOSE,	/* Window already closed in rt_samples */
	FLS_PPE_CONN_EXCEPTION_COUNTERS_MAX
};

/*
 * PPE event global counters
 */
enum fls_ppe_gbl_counters {
	FLS_PPE_GBL_TOTAL_PACKET_CBS = 0,	/* Total stc_packet_cb calls across all conns */
	FLS_PPE_GBL_TOTAL_DEF_EVENTS,		/* Total DEF events created */
	FLS_PPE_GBL_TOTAL_XL_EVENTS,		/* Total XL events created */
	FLS_PPE_GBL_TOTAL_XXL_EVENTS,		/* Total XXL events created */
	FLS_PPE_GBL_COUNTERS_MAX
};

/*
 * PPE event global exception counters
 */
enum fls_ppe_gbl_exception_counters {
	FLS_PPE_GBL_EXCEPTION_NULL_CMN = 0,		/* NULL cmn on stc_packet_cb entry */
	FLS_PPE_GBL_EXCEPTION_INVALID_RT_FLAGS,		/* Invalid rt_flags in rt_samples */
	FLS_PPE_GBL_EXCEPTION_INVALID_CMN_STATE,	/* NULL orig/reply in rt_samples */
	FLS_PPE_GBL_EXCEPTION_INVALID_WINDOW_CLOSE,	/* Window already closed in rt_samples */
	FLS_PPE_GBL_EXCEPTION_COUNTERS_MAX
};
#endif /* NSS_NSM_PPE_MODE */

bool fls_stats_init(void);
void fls_stats_deinit(void);

#endif /* __FLS_STATS_H */
