/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#include <linux/types.h>
#include <linux/spinlock.h>

#include "fls_conn.h"
#include "fls_event.h"
#include "fls_config.h"
#include "fls_debug.h"

static struct fls_event event;

/*
 * event_lock protects the shared static `event` build-and-enqueue
 * sequence below. fls_def_sensor_event_create() is invoked both from
 * SFE hrtimer callbacks (hardirq context, per-connection, potentially
 * concurrent across CPUs) and from the PPE STC packet callback (which
 * already holds fct.lock in hardirq context). Neither caller serializes
 * against the other, so without this lock concurrent invocations can
 * interleave writes into `event` and enqueue a corrupted mix of two
 * connections' data. Must be taken with irqsave since callers run in
 * hardirq context.
 */
static DEFINE_SPINLOCK(event_lock);

/*
 * fls_def_sensor_window_to_event_window()
 *	Copies accumulated statistics from the originator and reply sensor windows
 *	into the event window structure, then resets both source windows to zero
 *	so they are ready for the next sampling interval.
 */
void fls_def_sensor_window_to_event_window(struct fls_def_sensor_window *orig_sw, struct fls_def_sensor_window *repl_sw, struct fls_def_event_window *ew)
{
	ew->orig_packets = orig_sw->packets;
	ew->orig_bytes = orig_sw->bytes;
	ew->orig_bytes_min = orig_sw->bytes_min;
	ew->orig_bytes_max = orig_sw->bytes_max;
	ew->orig_delta_sum = orig_sw->delta_sum;
	ew->orig_delta_min = orig_sw->delta_min;
	ew->orig_delta_max = orig_sw->delta_max;
	ew->orig_bursts = orig_sw->bursts;
	ew->orig_burst_sz_sum = orig_sw->burst_sz_sum;
	ew->orig_burst_sz_min = orig_sw->burst_sz_min;
	ew->orig_burst_sz_max = orig_sw->burst_sz_max;
	ew->orig_burst_dur_sum = orig_sw->burst_dur_sum;
	ew->orig_burst_dur_min = orig_sw->burst_dur_min;
	ew->orig_burst_dur_max = orig_sw->burst_dur_max;

	FLS_TRACE("orig: pkts=%u bytes=%u delta_sum=%llu bursts=%u\n",
			ew->orig_packets, ew->orig_bytes, ew->orig_delta_sum, ew->orig_bursts);

	/*
	 * Reset originator window counters so the next sampling interval
	 * starts from zero.
	 */
	orig_sw->packets = 0;
	orig_sw->bytes = 0;
	orig_sw->bytes_min = 0;
	orig_sw->bytes_max = 0;
	orig_sw->delta_sum = 0;
	orig_sw->delta_min = 0;
	orig_sw->delta_max = 0;
	orig_sw->bursts = 0;
	orig_sw->burst_sz_sum = 0;
	orig_sw->burst_sz_min = 0;
	orig_sw->burst_sz_max = 0;
	orig_sw->burst_dur_sum = 0;
	orig_sw->burst_dur_min = 0;
	orig_sw->burst_dur_max = 0;

	/*
	 * Copy reply direction statistics into the event window.
	 */
	ew->ret_packets = repl_sw->packets;
	ew->ret_bytes = repl_sw->bytes;
	ew->ret_bytes_min = repl_sw->bytes_min;
	ew->ret_bytes_max = repl_sw->bytes_max;
	ew->ret_delta_sum = repl_sw->delta_sum;
	ew->ret_delta_min = repl_sw->delta_min;
	ew->ret_delta_max = repl_sw->delta_max;
	ew->ret_bursts = repl_sw->bursts;
	ew->ret_burst_sz_sum = repl_sw->burst_sz_sum;
	ew->ret_burst_sz_min = repl_sw->burst_sz_min;
	ew->ret_burst_sz_max = repl_sw->burst_sz_max;
	ew->ret_burst_dur_sum = repl_sw->burst_dur_sum;
	ew->ret_burst_dur_min = repl_sw->burst_dur_min;
	ew->ret_burst_dur_max = repl_sw->burst_dur_max;

	FLS_TRACE("repl: pkts=%u bytes=%u delta_sum=%llu bursts=%u\n",
			ew->ret_packets, ew->ret_bytes, ew->ret_delta_sum, ew->ret_bursts);

	/*
	 * Reset reply window counters so the next sampling interval
	 * starts from zero.
	 */
	repl_sw->packets = 0;
	repl_sw->bytes = 0;
	repl_sw->bytes_min = 0;
	repl_sw->bytes_max = 0;
	repl_sw->delta_sum = 0;
	repl_sw->delta_min = 0;
	repl_sw->delta_max = 0;
	repl_sw->bursts = 0;
	repl_sw->burst_sz_sum = 0;
	repl_sw->burst_sz_min = 0;
	repl_sw->burst_sz_max = 0;
	repl_sw->burst_dur_sum = 0;
	repl_sw->burst_dur_min = 0;
	repl_sw->burst_dur_max = 0;
}

/*
 * fls_def_sensor_event_create()
 *	Builds and enqueues an FLS event for the given connection.
 *	Handles DEF (regular windowed), XL (extra-large), and XXL (extra-extra-large)
 *	event types. For XL/XXL events only the large window sample is used;
 *	for DEF events all configured samples and windows are transferred.
 *	The event is only sent to the RFS queue when sendevent is true.
 */
void fls_def_sensor_event_create(struct fls_conn *conn, ktime_t time, enum fls_rfs_event_types type)
{
	bool sendevent = conn->stats.isd.sendevent;
	uint32_t i;
	struct fls_conn *orig;
	struct fls_conn *reverse;
	unsigned long irqflags;

	if (!conn->reverse) {
		FLS_WARN("%p cannot create event for unidirectional flow.", conn);
		atomic_inc(&conn->fls_conn_exception_counters[FLS_CONN_EXCEPTION_CANNOT_CREATE_EVENT_UNIDIR_FLOW]);
		return;
	}

	/*
	 * Resolve orig/reply pointers so that event fields are always
	 * populated from the originator's perspective regardless of which
	 * direction this connection object represents.
	 */
	if (conn->dir == FLS_CONN_DIRECTION_ORIG) {
		orig = conn;
		reverse = conn->reverse;
	} else {
		orig = conn->reverse;
		reverse = conn;
	}

	/*
	 * Populate the event header with connection identity fields.
	 * The dir field is set to FLS_EVENT_DIR_MARKER to indicate this
	 * is a bidirectional event carrying both orig and reply windows.
	 */
	spin_lock_irqsave(&event_lock, irqflags);

	event.event_type = type;

	event.dir = FLS_EVENT_DIR_MARKER;
	event.ip_version = conn->ip_version;
	event.protocol = conn->protocol;

	event.orig_src_port = orig->src_port;
	event.orig_dest_port = orig->dest_port;
	event.orig_src_ip[0] = orig->src_ip[0];
	event.orig_src_ip[1] = orig->src_ip[1];
	event.orig_src_ip[2] = orig->src_ip[2];
	event.orig_src_ip[3] = orig->src_ip[3];
	event.orig_dest_ip[0] = orig->dest_ip[0];
	event.orig_dest_ip[1] = orig->dest_ip[1];
	event.orig_dest_ip[2] = orig->dest_ip[2];
	event.orig_dest_ip[3] = orig->dest_ip[3];

	/*
	 * Populate reply-direction address fields from the reverse connection.
	 */
	event.ret_src_port = reverse->src_port;
	event.ret_dest_port = reverse->dest_port;
	event.ret_src_ip[0] = reverse->src_ip[0];
	event.ret_src_ip[1] = reverse->src_ip[1];
	event.ret_src_ip[2] = reverse->src_ip[2];
	event.ret_src_ip[3] = reverse->src_ip[3];
	event.ret_dest_ip[0] = reverse->dest_ip[0];
	event.ret_dest_ip[1] = reverse->dest_ip[1];
	event.ret_dest_ip[2] = reverse->dest_ip[2];
	event.ret_dest_ip[3] = reverse->dest_ip[3];
	event.timestamp = time;

	if (type == FLS_RFS_EVENT_TYPE_XXL) {
		/*
		 * sample[0].window[0] contains large window data.
		 * window will be closed until next sample starts.
		 */
		FLS_TRACE("src_ip: %x dest_ip:%x src_port:%d dest_port;%d\n", event.orig_src_ip[0], event.orig_dest_ip[0], event.orig_src_port, event.orig_dest_port);
		FLS_TRACE("ret_src_ip: %x ret_dest_ip:%x ret_src_port:%d ret_dest_port;%d\n", event.ret_src_ip[0], event.ret_dest_ip[0], event.ret_src_port, event.ret_dest_port);
		fls_def_sensor_window_to_event_window(&orig->stats.isd.xxl_sample.window[FLS_DEF_SENSOR_WINDOW_LG], &reverse->stats.isd.xxl_sample.window[FLS_DEF_SENSOR_WINDOW_LG],&event.def_event.samples[0].window[0]);
		orig->stats.isd.xxl_sample.last_packet_time = 0;
		reverse->stats.isd.xxl_sample.last_packet_time = 0;
		orig->stats.isd.xxl_sample.sample_start_time = time;
		reverse->stats.isd.xxl_sample.sample_start_time = time;

		event.def_event.window_length[0] = fls_config_xxl_window;
		event.def_event.sample_count = 1;
		FLS_TRACE("xxl_window_len;%d\n", event.def_event.window_length[0]);

		if (sendevent && !fls_rfs_enqueue(&event)) {
			FLS_TRACE("XXL Event dropped!\n");
			atomic_inc(&orig->fls_conn_exception_counters[FLS_CONN_EXCEPTION_RFS_ENQUEUE_XXL_FAIL]);
			atomic_inc(&reverse->fls_conn_exception_counters[FLS_CONN_EXCEPTION_RFS_ENQUEUE_XXL_FAIL]);
			spin_unlock_irqrestore(&event_lock, irqflags);
			return;
		}

		FLS_TRACE("XXL event enqueued: conn %p\n", conn);

		if (sendevent) {
			atomic_inc(&orig->fls_conn_counters[FLS_CONN_RFS_ENQUEUE_XXL]);
			atomic_inc(&reverse->fls_conn_counters[FLS_CONN_RFS_ENQUEUE_XXL]);
		}

		orig->stats.isd.sendevent = true;
		reverse->stats.isd.sendevent = true;
		spin_unlock_irqrestore(&event_lock, irqflags);
		return;
	}

	if (type == FLS_RFS_EVENT_TYPE_XL) {
		/*
		 * sample[0].window[0] contains large window data.
		 * window will be closed until next sample starts.
		 */
		fls_def_sensor_window_to_event_window(&orig->stats.isd.xl_sample.window[FLS_DEF_SENSOR_WINDOW_LG], &reverse->stats.isd.xl_sample.window[FLS_DEF_SENSOR_WINDOW_LG],&event.def_event.samples[0].window[0]);

		orig->stats.isd.xl_sample.last_packet_time = 0;
		reverse->stats.isd.xl_sample.last_packet_time = 0;
		orig->stats.isd.xl_sample.sample_start_time = time;
		reverse->stats.isd.xl_sample.sample_start_time = time;

		event.def_event.window_length[0] = fls_config_xl_window;
		event.def_event.sample_count = 1;

		if (sendevent && !fls_rfs_enqueue(&event)) {
			FLS_WARN("XL Event dropped!\n");
			atomic_inc(&orig->fls_conn_exception_counters[FLS_CONN_EXCEPTION_RFS_ENQUEUE_XL_FAIL]);
			atomic_inc(&reverse->fls_conn_exception_counters[FLS_CONN_EXCEPTION_RFS_ENQUEUE_XL_FAIL]);
			spin_unlock_irqrestore(&event_lock, irqflags);
			return;
		}
		FLS_TRACE("XL event enqueued: conn %p\n", conn);

		if (sendevent) {
			atomic_inc(&orig->fls_conn_counters[FLS_CONN_RFS_ENQUEUE_XL]);
			atomic_inc(&reverse->fls_conn_counters[FLS_CONN_RFS_ENQUEUE_XL]);
		}

		orig->stats.isd.sendevent = true;
		reverse->stats.isd.sendevent = true;
		spin_unlock_irqrestore(&event_lock, irqflags);
		return;
	}

	event.def_event.sample_count = fls_config_sample_count;
	for (i = 0; i < FLS_CONFIG_WINDOWS; i++) {
		event.def_event.window_length[i] = fls_config_window_sz[i];
		FLS_TRACE("def_event.window_length for %d window:%d\n", i, event.def_event.window_length[i]);
	}

	for (i = 0; i < fls_config_sample_count; i++) {
		uint32_t j;

		for (j = 0; j < FLS_CONFIG_WINDOWS; j++) {
			FLS_TRACE("src_ip: %x dest_ip:%x src_port:%d dest_port;%d\n", event.orig_src_ip[0], event.orig_dest_ip[0], event.orig_src_port, event.orig_dest_port);
			FLS_TRACE("ret_src_ip: %x ret_dest_ip:%x ret_src_port:%d ret_dest_port;%d\n", event.ret_src_ip[0], event.ret_dest_ip[0], event.ret_src_port, event.ret_dest_port);
			FLS_TRACE("sample_count: %d window:%d\n", i, j);
			fls_def_sensor_window_to_event_window(&orig->stats.isd.samples[i].window[j], &reverse->stats.isd.samples[i].window[j], &event.def_event.samples[i].window[j]);
			orig->stats.isd.samples[i].window[j].open = true;
			reverse->stats.isd.samples[i].window[j].open = true;
		}
		orig->stats.isd.samples[i].last_packet_time = 0;
		reverse->stats.isd.samples[i].last_packet_time = 0;
	}

	if (!fls_rfs_enqueue(&event)) {
		FLS_WARN("Event dropped!\n");
		atomic_inc(&orig->fls_conn_exception_counters[FLS_CONN_EXCEPTION_RFS_ENQUEUE_DEF_FAIL]);
		atomic_inc(&reverse->fls_conn_exception_counters[FLS_CONN_EXCEPTION_RFS_ENQUEUE_DEF_FAIL]);
		spin_unlock_irqrestore(&event_lock, irqflags);
		return;
	}

	atomic_inc(&orig->fls_conn_counters[FLS_CONN_RFS_EVENT_TYPE_DEF]);
	atomic_inc(&reverse->fls_conn_counters[FLS_CONN_RFS_EVENT_TYPE_DEF]);

	FLS_TRACE("DEF event enqueued: conn %p type %d\n", conn, type);
	spin_unlock_irqrestore(&event_lock, irqflags);
}
