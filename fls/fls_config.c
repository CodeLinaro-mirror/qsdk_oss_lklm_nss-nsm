/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#include "fls_debug.h"
#include "fls_flow.h"
#include "fls_stats.h"
#include <linux/version.h>
#ifndef FLS_LITE_ENABLE
#include <ecm_ae_classifier_public.h>
#endif
#ifdef NSS_NSM_PPE_MODE
#include "fls_ppe_event.h"
#endif

/*
 * Sysctl handlers take a const ctl_table from kernel 6.11 onwards.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 11, 0)
#define FLS_CTL_TABLE const struct ctl_table
#else
#define FLS_CTL_TABLE struct ctl_table
#endif

#define FLS_DEBUG_LEVEL_DEFAULT FLS_DEBUG_LEVEL_ERROR

uint32_t fls_debug_level_current;
static uint32_t fls_config_level_min = FLS_DEBUG_LEVEL_NONE;
static uint32_t fls_config_level_max = FLS_DEBUG_LEVEL_MAX - 1;
static struct ctl_table_header *fls_config_header;
static struct proc_dir_entry *fls_config_pentry;

static struct ctl_table fls_config_table_udp_clf[] = {
	{
		.procname	= "debug",
		.data		= &fls_debug_level_current,
		.maxlen		= sizeof(fls_debug_level_current),
		.extra1		= &fls_config_level_min,
		.extra2		= &fls_config_level_max,
		.mode		= 0644,
		.proc_handler	= &proc_douintvec_minmax,
	},
	{ }
};

#ifndef FLS_LITE_ENABLE
static uint32_t fls_config_sample_count_min = 1;
static uint32_t fls_config_sample_count_max = FLS_CONFIG_MAX_SAMPLE_COUNT;
static uint32_t fls_config_bool_min = 0;

/*
 * fls_config_sample_timer_freq_ppe()
 *	Updates PPE STC XL/XXL iteration counts whenever the XL or XXL window size is reconfigured.
 */
#ifdef NSS_NSM_PPE_MODE
static void fls_config_sample_timer_freq_ppe(uint32_t fls_config_xl_window, uint32_t fls_config_xxl_window) {
	gbl_ppe_fls.xl_count_iter = fls_config_xl_window / fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD];
	gbl_ppe_fls.xxl_count_iter = fls_config_xxl_window / fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD];
	FLS_INFO("gbl_ppe_fls.xl_count_iter: %d gbl_ppe_fls.xxl_count_iter:%d\n", gbl_ppe_fls.xl_count_iter, gbl_ppe_fls.xxl_count_iter);
}
#endif

static uint32_t fls_config_bool_max = 1;

/*
 * fls_config_sample_timer_freq_handler()
 *	Handler for "xl_window" and "xxl_window" proc entries.
 *	Recomputes the GCD-based timer tick counts and, on PPE builds,
 *	propagates the new window sizes to the PPE STC hardware.
 */
static int fls_config_sample_timer_freq_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	int ret;
	uint32_t tmp_xl, tmp_xxl, tmp;

	ret = proc_dointvec(table, write, buffer, lenp, ppos);

	if (write) {
		/*
		 * Find greatest common factor using Euclidean method
		 */
		tmp_xl = fls_config_xl_window;
		tmp_xxl = fls_config_xxl_window;
		while(tmp_xxl != 0) {
			tmp = tmp_xxl;
			tmp_xxl = tmp_xl % tmp_xxl;
			tmp_xl = tmp;
		}
		fls_config_sample_freq = tmp_xl;

		FLS_INFO("XL/XXL sample Frequency: %u\n", fls_config_sample_freq);

#ifdef NSS_NSM_PPE_MODE
		/*
		 * For PPE SAWF statistics the HW sampling timer is 600 ms.
		 * fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD] carries the
		 * medium (600 ms) window size as configured by ifli.
		 */
		if (fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD]) {
			fls_config_sample_timer_freq_ppe(fls_config_xl_window, fls_config_xxl_window);
		}
#endif
	}

	return ret;
}

/*
 * fls_config_event_offset_handler()
 *	Handler for "event_offset" proc entry.
 */
static int fls_config_event_offset_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	return proc_douintvec(table, write, buffer, lenp, ppos);
}

/*
 * fls_config_max_events_handler()
 *	Handler for "max_events" proc entry.
 */
static int fls_config_max_events_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	int ret;

	ret = proc_dointvec(table, write, buffer, lenp, ppos);
	if (ret || !write) {
		return ret;
	}

#ifdef NSS_NSM_PPE_MODE
	/*
	 * Re-derive the default of "ppe_stop_evict": evict on STOP_CMD in normal
	 * mode, but not in debug mode (max_events == -1) so reclassification can
	 * be observed repeatedly. It can still be overridden afterwards.
	 */
	fls_config_ppe_stop_evict = (fls_config_max_events != -1);
#endif

	return ret;
}

/*
 * fls_config_window_sz_handler()
 *	Handler for "window_sz" proc entry.
 */
static int fls_config_window_sz_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	int ret;

	ret = proc_dointvec(table, write, buffer, lenp, ppos);
	if (ret || !write) {
		return ret;
	}

	/*
	 * PPE must be programmed with the medium (600 ms) sampling window.
	 * fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD] carries that value.
	 * xl_count_iter/xxl_count_iter are derived from this window size, so
	 * they must be recomputed whenever it changes.
	 */
#ifdef NSS_NSM_PPE_MODE
	ppe_stc_sampling_time_set_buff(fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD]);
	if (fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD]) {
		fls_config_sample_timer_freq_ppe(fls_config_xl_window, fls_config_xxl_window);
	}
#endif

	return ret;
}

/*
 * fls_config_burst_thresh_handler()
 *	Handler for "burst_thresh" proc entry.
 */
static int fls_config_burst_thresh_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	int ret;

	ret = proc_dointvec(table, write, buffer, lenp, ppos);
	if (ret || !write) {
		return ret;
	}

	return ret;
}

/*
 * fls_config_burst_short_intvl_handler()
 *	Handler for "burst_short_intvl" proc entry.
 */
static int fls_config_burst_short_intvl_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	int ret;

	ret = proc_dointvec(table, write, buffer, lenp, ppos);
	if (ret || !write) {
		return ret;
	}

	return ret;
}

/*
 * fls_config_burst_long_intvl_handler()
 *	Handler for "burst_long_intvl" proc entry.
 */
static int fls_config_burst_long_intvl_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	int ret;

	ret = proc_dointvec(table, write, buffer, lenp, ppos);
	if (ret || !write) {
		return ret;
	}

	return ret;
}

/*
 * fls_config_xxl_sz_threshold_handler()
 *	Handler for "xxl_sz_threshold" proc entry.
 */
static int fls_config_xxl_sz_threshold_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	int ret;

	ret = proc_douintvec(table, write, buffer, lenp, ppos);
	if (ret || !write) {
		return ret;
	}

	/*
	 * Program PPE with the XL/XXL burst size threshold.
	 */
#ifdef NSS_NSM_PPE_MODE
	ppe_stc_burst_threshold_set(fls_config_xxl_sz_threshold);
#endif

	return ret;
}

/*
 * fls_config_xxl_short_handler()
 *	Handler for "xxl_short" proc entry.
 */
static int fls_config_xxl_short_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	int ret;

	ret = proc_douintvec(table, write, buffer, lenp, ppos);
	if (ret || !write) {
		return ret;
	}

	/*
	 * Program PPE with the XL/XXL burst short interval.
	 */
#ifdef NSS_NSM_PPE_MODE
	ppe_stc_burst_short_interval_set(fls_config_xxl_short);
#endif

	return ret;
}

/*
 * fls_config_xxl_long_handler()
 *	Handler for "xxl_long" proc entry.
 */
static int fls_config_xxl_long_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	int ret;

	ret = proc_douintvec(table, write, buffer, lenp, ppos);
	if (ret || !write) {
		return ret;
	}

	/*
	 * Program PPE with the XL/XXL burst long interval.
	 */
#ifdef NSS_NSM_PPE_MODE
	ppe_stc_burst_long_interval_set(fls_config_xxl_long);
#endif

	return ret;
}

/*
 * fls_config_conn_timeout_handler()
 *	Handler for "conn_timeout" proc entry.
 */
static int fls_config_conn_timeout_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	return proc_dointvec(table, write, buffer, lenp, ppos);
}

/*
 * fls_config_handler()
 *	Handler for "debug" proc entry.
 */
static int fls_config_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	return proc_douintvec_minmax(table, write, buffer, lenp, ppos);
}

/*
 * fls_config_sample_count_handler()
 *	Handler for "sample_count" proc entry.
 */
static int fls_config_sample_count_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	return proc_douintvec_minmax(table, write, buffer, lenp, ppos);
}

/*
 * fls_config_stats_bytes_en_handler()
 *	Handler for "stats_bytes_en" proc entry.
 */
static int fls_config_stats_bytes_en_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	return proc_douintvec_minmax(table, write, buffer, lenp, ppos);
}

/*
 * fls_config_stats_ipat_en_handler()
 *	Handler for "stats_ipat_en" proc entry.
 */
static int fls_config_stats_ipat_en_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	return proc_douintvec_minmax(table, write, buffer, lenp, ppos);
}

/*
 * fls_config_stop_forever_handler()
 *	Handler for "stop_forever" proc entry.
 */
static int fls_config_stop_forever_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	return proc_douintvec_minmax(table, write, buffer, lenp, ppos);
}

/*
 * fls_config_ppe_stop_evict_handler()
 *	Handler for "ppe_stop_evict" proc entry.
 */
static int fls_config_ppe_stop_evict_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	return proc_douintvec_minmax(table, write, buffer, lenp, ppos);
}

/*
 * fls_config_stats_burst_en_handler()
 *	Handler for "stats_burst_en" proc entry.
 */
static int fls_config_stats_burst_en_handler(FLS_CTL_TABLE *table, int write, void __user *buffer, size_t *lenp, loff_t *ppos) {
	return proc_douintvec_minmax(table, write, buffer, lenp, ppos);
}

static struct ctl_table fls_config_table[] = {
	{
		.procname	= "debug",
		.data		= &fls_debug_level_current,
		.maxlen		= sizeof(fls_debug_level_current),
		.extra1		= &fls_config_level_min,
		.extra2		= &fls_config_level_max,
		.mode		= 0644,
		.proc_handler	= &fls_config_handler,
	},
	{
		.procname	= "event_offset",
		.data		= &fls_config_delay,
		.maxlen		= sizeof(fls_config_delay),
		.mode		= 0644,
		.proc_handler	= &fls_config_event_offset_handler,
	},
	{
		.procname	= "max_events",
		.data		= &fls_config_max_events,
		.maxlen		= sizeof(fls_config_delay),
		.mode		= 0644,
		.proc_handler	= &fls_config_max_events_handler,
	},
	{
		.procname	= "window_sz",
		.data		= fls_config_window_sz,
		.maxlen		= sizeof(fls_config_window_sz),
		.mode		= 0644,
		.proc_handler	= &fls_config_window_sz_handler,
	},
	{
		.procname	= "sample_count",
		.data		= &fls_config_sample_count,
		.maxlen		= sizeof(fls_config_sample_count),
		.extra1		= &fls_config_sample_count_min,
		.extra2		= &fls_config_sample_count_max,
		.mode		= 0644,
		.proc_handler	= &fls_config_sample_count_handler,
	},
	{
		.procname	= "pkts_hwm",
		.data		= &fls_config_pkts_hwm,
		.maxlen		= sizeof(fls_config_pkts_hwm),
		.mode		= 0644,
		.proc_handler	= &proc_douintvec,
	},
	{
		.procname	= "bytes_hwm",
		.data		= &fls_config_bytes_hwm,
		.maxlen		= sizeof(fls_config_bytes_hwm),
		.mode		= 0644,
		.proc_handler	= &proc_douintvec,
	},
	{
		.procname	= "stats_bytes_en",
		.data		= &fls_config_bytes,
		.maxlen		= sizeof(fls_config_bytes),
		.extra1		= &fls_config_bool_min,
		.extra2		= &fls_config_bool_max,
		.mode		= 0644,
		.proc_handler	= &fls_config_stats_bytes_en_handler,
	},
	{
		.procname	= "stats_ipat_en",
		.data		= &fls_config_ipat,
		.maxlen		= sizeof(fls_config_ipat),
		.extra1		= &fls_config_bool_min,
		.extra2		= &fls_config_bool_max,
		.mode		= 0644,
		.proc_handler	= &fls_config_stats_ipat_en_handler,
	},
	{
		.procname	= "stop_forever",
		.data		= &fls_config_stop_forever,
		.maxlen		= sizeof(fls_config_stop_forever),
		.extra1		= &fls_config_bool_min,
		.extra2		= &fls_config_bool_max,
		.mode		= 0644,
		.proc_handler	= &fls_config_stop_forever_handler,
	},
	{
		.procname	= "ppe_stop_evict",
		.data		= &fls_config_ppe_stop_evict,
		.maxlen		= sizeof(fls_config_ppe_stop_evict),
		.extra1		= &fls_config_bool_min,
		.extra2		= &fls_config_bool_max,
		.mode		= 0644,
		.proc_handler	= &fls_config_ppe_stop_evict_handler,
	},
	{
		.procname	= "stats_burst_en",
		.data		= &fls_config_burst,
		.maxlen		= sizeof(fls_config_burst),
		.extra1		= &fls_config_bool_min,
		.extra2		= &fls_config_bool_max,
		.mode		= 0644,
		.proc_handler	= &fls_config_stats_burst_en_handler,
	},
	{
		.procname	= "burst_thresh",
		.data		= fls_config_burst_threshold,
		.maxlen		= sizeof(fls_config_burst_threshold),
		.mode		= 0644,
		.proc_handler	= &fls_config_burst_thresh_handler,
	},
	{
		.procname	= "burst_short_intvl",
		.data		= fls_config_burst_short_intvl,
		.maxlen		= sizeof(fls_config_burst_short_intvl),
		.mode		= 0644,
		.proc_handler	= &fls_config_burst_short_intvl_handler,
	},
	{
		.procname	= "burst_long_intvl",
		.data		= fls_config_burst_long_intvl,
		.maxlen		= sizeof(fls_config_burst_long_intvl),
		.mode		= 0644,
		.proc_handler	= &fls_config_burst_long_intvl_handler
	},
	{
		.procname	= "xxl_sz_threshold",
		.data		= &fls_config_xxl_sz_threshold,
		.maxlen		= sizeof(fls_config_xxl_sz_threshold),
		.mode		= 0644,
		.proc_handler	= &fls_config_xxl_sz_threshold_handler,
	},
	{
		.procname	= "xxl_short",
		.data		= &fls_config_xxl_short,
		.maxlen		= sizeof(fls_config_xxl_short),
		.mode		= 0644,
		.proc_handler	= &fls_config_xxl_short_handler,
	},
	{
		.procname	= "xxl_long",
		.data		= &fls_config_xxl_long,
		.maxlen		= sizeof(fls_config_xxl_long),
		.mode		= 0644,
		.proc_handler	= &fls_config_xxl_long_handler,
	},
	{
		.procname	= "xxl_window",
		.data		= &fls_config_xxl_window,
		.maxlen		= sizeof(fls_config_xxl_window),
		.mode		= 0644,
		.proc_handler	= fls_config_sample_timer_freq_handler,
	},
	{
		.procname	= "conn_timeout",
		.data		= &fls_conn_timeout,
		.maxlen		= sizeof(fls_conn_timeout),
		.mode		= 0644,
		.proc_handler	= &fls_config_conn_timeout_handler,
	},
	{
		.procname	= "xl_window",
		.data		= &fls_config_xl_window,
		.maxlen		= sizeof(fls_config_xl_window),
		.mode		= 0644,
		.proc_handler	= fls_config_sample_timer_freq_handler,
	},
	{ }
};

/*
 * fls_debug_ecm_flush_5tuple()
 *     Ask ECM to defunct the connection matching this 5-tuple, forcing a
 *     PPE-accelerated flow back to the SFE software path.
 */
static bool fls_debug_ecm_flush_5tuple(struct fls_cmdinfo *packetinfo)
{
	struct in6_addr src_ip6;
	struct in6_addr dst_ip6;
	char src_str[16];
	char dst_str[16];

	if (packetinfo->version == 4) {
		fls_conn_ipv4_sprint(packetinfo->src_ip[0], src_str, sizeof(src_str));
		fls_conn_ipv4_sprint(packetinfo->dst_ip[0], dst_str, sizeof(dst_str));
		FLS_WARN("ECM flush v4 request: proto=%u src=%s:%hu dst=%s:%hu (raw src_port=0x%04x dst_port=0x%04x)\n",
				packetinfo->protocol, src_str, ntohs(packetinfo->src_port),
				dst_str, ntohs(packetinfo->dst_port),
				packetinfo->src_port, packetinfo->dst_port);

		return ecm_ae_classifier_decelerate_v4_connection(packetinfo->src_ip[0],
								packetinfo->src_port,
								packetinfo->dst_ip[0],
								packetinfo->dst_port,
								packetinfo->protocol);
	}

	memcpy(&src_ip6, packetinfo->src_ip, sizeof(src_ip6));
	memcpy(&dst_ip6, packetinfo->dst_ip, sizeof(dst_ip6));

	FLS_WARN("ECM flush v6 request: proto=%u src=%pI6c:%hu dst=%pI6c:%hu (raw src_port=0x%04x dst_port=0x%04x)\n",
			packetinfo->protocol, &src_ip6, ntohs(packetinfo->src_port),
			&dst_ip6, ntohs(packetinfo->dst_port),
			packetinfo->src_port, packetinfo->dst_port);

	return ecm_ae_classifier_decelerate_v6_connection(src_ip6, packetinfo->src_port,
							dst_ip6, packetinfo->dst_port,
							packetinfo->protocol);
}

static ssize_t fls_config_pfsops_write(struct file *file, const char __user *buffer, size_t length, loff_t *ppos)
{
	int count;
	struct fls_cmdinfo packetinfo;
	struct fls_conn *conn;
	char src_str[16];
	char dst_str[16];
	bool found;

	count = min(length, sizeof(struct fls_cmdinfo));
	if (copy_from_user((char*)&packetinfo, buffer, count)) {
		FLS_ERROR("copy from user failed.\n");
		return -EFAULT;
	}

	if (packetinfo.version == 4) {
		fls_conn_ipv4_sprint(packetinfo.src_ip[0], src_str, sizeof(src_str));
		fls_conn_ipv4_sprint(packetinfo.dst_ip[0], dst_str, sizeof(dst_str));
		FLS_TRACE("FLS: Received cmd=%u ipv=%u proto=%u src=%s:%hu dst=%s:%hu\n",
				packetinfo.cmd, packetinfo.version, packetinfo.protocol,
				src_str, ntohs(packetinfo.src_port),
				dst_str, ntohs(packetinfo.dst_port));
	} else {
		struct in6_addr src_ip6;
		struct in6_addr dst_ip6;

		memcpy(&src_ip6, packetinfo.src_ip, sizeof(src_ip6));
		memcpy(&dst_ip6, packetinfo.dst_ip, sizeof(dst_ip6));
		FLS_TRACE("FLS: Received cmd=%u ipv=%u proto=%u src=%pI6c:%hu dst=%pI6c:%hu\n",
				packetinfo.cmd, packetinfo.version, packetinfo.protocol,
				&src_ip6, ntohs(packetinfo.src_port),
				&dst_ip6, ntohs(packetinfo.dst_port));
	}

	switch (packetinfo.cmd) {
	case FLS_PFS_RESULT:
		FLS_TRACE("\nFLS: Receive stop command.\n");

		/*
		 * Look up and dereference conn under the same fct.lock hold so a
		 * concurrent fls_conn_delete() cannot free it in between.
		 */
		spin_lock_bh(&fct.lock);
		conn = fls_conn_lookup_locked(packetinfo.version, packetinfo.protocol,
					packetinfo.src_ip,
					packetinfo.src_port,
					packetinfo.dst_ip,
					packetinfo.dst_port);
		if(conn) {
			conn->stats.isd.sendevent = false;
			conn->traffic_class = packetinfo.data.classid;

			if(conn->reverse) {
				conn->reverse->stats.isd.sendevent = false;
				conn->reverse->traffic_class = packetinfo.data.classid;
			}

			/*
			 * Every ppe_stc_*() API takes psp.lock internally, and ppe_drv_stc.c's
			 * own psp.lock critical sections call back into this module (delete_cb)
			 * while holding psp.lock. fct.lock must therefore never be held across
			 * a call into the PPE STC API, or the two locks can deadlock on each
			 * other (AB-BA). Every branch below drops fct.lock before making such
			 * a call.
			 *
			 * This leaves a narrow, accepted race: after fct.lock is dropped,
			 * `conn` could be deleted and its memory freed/reused for an unrelated
			 * connection before ppe_stc_evict_sawf_counter(conn) runs below.
			 * ppe_stc_evict_sawf_counter() only compares `conn` against stored
			 * handles (never dereferences it), so this cannot corrupt memory;
			 * worst case is evicting the wrong (recycled-pointer) flow's STC
			 * slot. Closing this fully would require reference-counting
			 * fls_conn across the unlock, which is out of scope here.
			 */
			if (fls_config_max_events != -1 && fls_config_stop_forever) {
#ifdef NSS_NSM_PPE_MODE
				if (conn->ae_mode == FLS_CONN_AE_MODE_PPE) {
					/* Stop stats collection for both directions */
					conn->flags &= ~PPE_FLS_CONNECTION_FLAG_DEF_ENABLE;
					if (conn->reverse) {
						conn->reverse->flags &= ~PPE_FLS_CONNECTION_FLAG_DEF_ENABLE;
					}
					spin_unlock_bh(&fct.lock);

					/* PPE flow stays accelerated; only free its STC slot (outside the lock) */
					ppe_stc_evict_sawf_counter(conn);
					break;
				}
#endif
				/* SFE flow: stop stats collection for both directions */
				conn->flags &= ~SFE_FLS_CONNECTION_FLAG_DEF_ENABLE;
				if (conn->reverse) {
					conn->reverse->flags &= ~SFE_FLS_CONNECTION_FLAG_DEF_ENABLE;
				}
				spin_unlock_bh(&fct.lock);
				break;
			}

			FLS_TRACE("Lookup succeed! Stop XXL collection (For this epoch).");
			fls_debug_print_conn_info(conn);
			spin_unlock_bh(&fct.lock);
		} else {
			spin_unlock_bh(&fct.lock);
			FLS_TRACE("Lookup failed!\n");
		}

		break;

	case FLS_PFS_EVENT:
		FLS_ERROR("FLSP + procfs is not supported %d.\n", packetinfo.cmd);
		break;

	case FLS_PFS_FLUSH:
		FLS_ERROR("FLSP + procfs is not supported %d.\n", packetinfo.cmd);
		break;

	case FLS_PFS_CLEAN_EVENTS:
		fls_rfs_clean_events();
		break;

	case FLS_PFS_REINSPECT:
		FLS_TRACE("\nFLS: Receive reinspect command.\n");

		/*
		 * Look up and dereference conn under the same fct.lock hold so a
		 * concurrent fls_conn_delete() cannot free it in between.
		 */
		spin_lock_bh(&fct.lock);
		conn = fls_conn_lookup_locked(packetinfo.version, packetinfo.protocol,
					packetinfo.src_ip,
					packetinfo.src_port,
					packetinfo.dst_ip,
					packetinfo.dst_port);
		if (conn) {
			FLS_WARN("Lookup succeeded! Resume stats collection.\n");

			fls_debug_print_conn_info(conn);
			spin_unlock_bh(&fct.lock);

			if (packetinfo.version == 4) {
				found = sfe_ipv4_fls_enable(packetinfo.protocol, packetinfo.src_ip[0], packetinfo.src_port,
							packetinfo.dst_ip[0], packetinfo.dst_port);
			} else {
				found = sfe_ipv6_fls_enable(packetinfo.protocol, packetinfo.src_ip, packetinfo.src_port,
							packetinfo.dst_ip, packetinfo.dst_port);
			}

			if (found) {
				/*
				 * Rearm must happen outside fct.lock: it calls hrtimer_cancel(),
				 * which can block waiting for a running timer callback to finish.
				 */
				if (conn->ae_mode == FLS_CONN_AE_MODE_SFE) {
					fls_def_sensor_conn_rearm(conn);
				}
			} else {
				FLS_WARN("SFE fls_enable did not find a matching connection-match for reinspect 5-tuple.\n");
				atomic_inc(&conn->fls_conn_exception_counters[FLS_CONN_EXCEPTION_REINSPECT_SFE_ENABLE_FAIL]);
				if (conn->reverse) {
					atomic_inc(&conn->reverse->fls_conn_exception_counters[FLS_CONN_EXCEPTION_REINSPECT_SFE_ENABLE_FAIL]);
				}
			}
			break;
		}
		spin_unlock_bh(&fct.lock);

		FLS_TRACE("Lookup failed! Flow may be in PPE, flushing 5-tuple via ECM.\n");
		if (!fls_debug_ecm_flush_5tuple(&packetinfo)) {
			FLS_WARN("ECM flush for reinspect 5-tuple did not find a matching connection.\n");
			atomic_inc(&fct.fls_gbl_exception_counters[FLS_GBL_EXCEPTION_REINSPECT_ECM_FLUSH_FAIL]);
		}
		break;

	default:
		FLS_ERROR("Unrecognized command %d.\n", packetinfo.cmd);
	}

	return count;
}

static const struct proc_ops fls_pfsops = {
	.proc_write = fls_config_pfsops_write,
	.proc_read = seq_read,
};
#endif

void fls_config_deinit(void)
{
	if (!udp_clf_enabled) {
		if (fls_config_pentry)
			proc_remove(fls_config_pentry);
	}

	if (fls_config_header) {
		unregister_sysctl_table(fls_config_header);
	}

#ifndef FLS_LITE_ENABLE
	fls_stats_deinit();
#endif
}

bool fls_config_init(void)
{
	fls_debug_level_current = FLS_DEBUG_LEVEL_DEFAULT;

	if (udp_clf_enabled) {
		fls_config_header = register_sysctl("net/fls-lite", fls_config_table_udp_clf);
		if (!fls_config_header) {
			FLS_ERROR("Failed to register fls sysctl table.\n");
			return false;
		}

		return true;
	}

#ifndef FLS_LITE_ENABLE
	fls_config_pentry = proc_create("fls_cmd", 0644, NULL, &fls_pfsops);
	if (!fls_config_pentry) {
		FLS_ERROR("Failed to register fls procfs cmd file\n");
		return false;
	}

	fls_config_header = register_sysctl("net/fls", fls_config_table);
	if (!fls_config_header) {
		FLS_ERROR("Failed to register fls sysctl table.\n");
		return false;
	}

	if (!fls_stats_init()) {
		FLS_ERROR("Failed to initialize fls debugfs statistics\n");
		return false;
	}
#endif
	return true;
}
