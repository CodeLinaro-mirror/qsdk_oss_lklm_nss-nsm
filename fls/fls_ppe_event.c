/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#include <linux/types.h>
#include <linux/ip.h>
#include <linux/inet.h>
#include <net/gro.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "fls_event.h"
#include "fls_conn.h"
#include "fls_ppe_event.h"
#include "fls_config.h"
#include "fls_debug.h"
#include "fls_stats.h"

/*
 * Default sensor configuration values used during fls_ppe_event_init().
 */
#define FLS_CONFIG_SENSOR_DELAY_DEF 0			/* No delay before first event; ifli sets event_offset (3000 ms) via sysctl */
#define FLS_CONFIG_SENSOR_SAMPLE_LEN_DEF 0		/* Sample length not configured at init */
#define FLS_CONFIG_SENSOR_MAX_EVENTS_DEF -1		/* Unlimited events by default */
#define FLS_CONFIG_SENSOR_DYNAMIC_SAMPLES_DEF true	/* Dynamic sample sizing enabled */

/*
 * Burst flag definitions
 */
#define FLS_BURST_FLAG_NONE 0x0
#define FLS_BURST_FLAG_OPEN 0x1
#define FLS_BURST_FLAG_CLOSE 0x2
#define FLS_BURST_FLAG_OPEN_CLOSE 0x3
#define FLS_BURST_FLAG_CLOSE_OPEN 0x4

/*
 * gbl_ppe_fls
 *	Global FLS data structure instance
 */
struct fls_ppe_gbl_data gbl_ppe_fls;
static struct workqueue_struct *fls_ppe_evict_wq;

/*
 * fls_ppe_event_bytes_record()
 *	Accumulates byte and packet counters from the PPE STC hardware into the
 *	large window of the given sample. On the first packet, values are
 *	initialized directly; on subsequent packets, totals are accumulated and
 *	per-packet min/max byte sizes are tracked.
 */
static void fls_ppe_event_bytes_record(struct fls_def_sensor_sample *sample, struct ppe_stc_fls_counter *flow_stats)
{
	if (flow_stats->matched_pkts == 0) {
		return;
	}

	/*
	 * First packet in this window: initialize counters directly
	 * rather than accumulating, to avoid adding to stale zeros.
	 */
	if (sample->window[FLS_DEF_SENSOR_WINDOW_LG].packets == 0) {
		FLS_TRACE("bytes_record: first pkt sample %p pkts %u bytes %llu\n",
				sample, flow_stats->matched_pkts, flow_stats->matched_bytes);
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].packets = flow_stats->matched_pkts;
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes = flow_stats->matched_bytes;
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_min = flow_stats->bytes_min;
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_max = flow_stats->bytes_max;
		return;
	}

	sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes += flow_stats->matched_bytes;
	sample->window[FLS_DEF_SENSOR_WINDOW_LG].packets += flow_stats->matched_pkts;
	if (flow_stats->bytes_min < sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_min) {
		FLS_TRACE("bytes_record: new bytes_min %u (was %u)\n",
				flow_stats->bytes_min, sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_min);
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_min = flow_stats->bytes_min;
	}

	if (flow_stats->bytes_max > sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_max) {
		FLS_TRACE("bytes_record: new bytes_max %u (was %u)\n",
				flow_stats->bytes_max, sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_max);
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_max = flow_stats->bytes_max;
	}

	FLS_TRACE("bytes_record: sample %p total pkts %u bytes %u min %u max %u\n",
			sample, sample->window[FLS_DEF_SENSOR_WINDOW_LG].packets,
			sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes,
			sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_min,
			sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_max);
}

/*
 * fls_ppe_event_burst_open()
 *	Initializes a burst tracking entry with the start timestamp and initial
 *	byte size reported by the PPE STC hardware, and marks the burst as active.
 */
static void fls_ppe_event_burst_open(struct fls_def_sensor_burst *burst_data, struct ppe_stc_fls_counter *flow_stats) {
	FLS_TRACE("burst_open: burst_data %p sz %u ts %lld\n",
			burst_data, flow_stats->burst_is_bytes, (long long)flow_stats->burst_timestamp);
	burst_data->start = flow_stats->burst_timestamp;
	burst_data->last = flow_stats->burst_timestamp;
	burst_data->sz = flow_stats->burst_oc_bytes;
	burst_data->elapsed = 0;
	burst_data->active = true;
}

/*
 * fls_ppe_event_burst_close()
 *	Finalizes the active burst for the given window by recording its duration
 *	and size into the window's running burst statistics (sum, min, max), then
 *	clears the burst tracking state. If no burst was active, the burst data
 *	is simply zeroed out.
 */
static void fls_ppe_event_burst_close(struct fls_def_sensor_window *window, uint32_t close_ts)
{
	uint64_t dur;
	if (!window->burst_data.active) {
		FLS_TRACE("burst_close: window %p burst not active, skipping\n", window);
		memset(&(window->burst_data), 0, sizeof(struct fls_def_sensor_burst));
		return;
	}

	/*
	 * Duration calculation must account for cross-window bursts.
	 * burst_timestamp and flow_timestamp are window-relative (0..window_sz ns),
	 * so close_ts - start is only valid when both are from the same window.
	 * For bursts that span one or more prior windows, burst_data.elapsed
	 * carries the accumulated duration from those windows:
	 *   - Same-window burst: elapsed == 0, dur = close_ts - start
	 *   - Cross-window burst: elapsed > 0, start == 0 (burst was already
	 *     running at the start of the current window), dur = elapsed + close_ts
	 */
	if (window->burst_data.elapsed > 0) {
		/* Cross-window: start is 0 (window boundary), add elapsed from prior windows */
		dur = window->burst_data.elapsed + (uint64_t)close_ts;
	} else {
		/* Same-window: normal subtraction, saturate to zero on underflow */
		dur = ((ktime_t)close_ts >= window->burst_data.start)
			? ((ktime_t)close_ts - window->burst_data.start)
			: 0;
	}
	/*
	 * First burst in this window: initialize running stats directly.
	 */
	if (window->bursts == 0) {
		window->burst_dur_sum = dur;
		window->burst_dur_min = dur;
		window->burst_dur_max = dur;

		window->burst_sz_sum = window->burst_data.sz;
		window->burst_sz_min = window->burst_data.sz;
		window->burst_sz_max = window->burst_data.sz;

		memset(&(window->burst_data), 0, sizeof(struct fls_def_sensor_burst));
		window->bursts++;
		return;
	}

	window->bursts++;
	FLS_TRACE("burst_close: window %p bursts %u dur %lld sz %u\n",
			window, window->bursts, (long long)dur, window->burst_data.sz);

	window->burst_dur_sum += dur;
	if (dur < window->burst_dur_min) {
		window->burst_dur_min = dur;
	}
	if (dur > window->burst_dur_max) {
		window->burst_dur_max = dur;
	}

	window->burst_sz_sum += window->burst_data.sz;
	if (window->burst_data.sz < window->burst_sz_min) {
		window->burst_sz_min = window->burst_data.sz;
	}
	if (window->burst_data.sz > window->burst_sz_max) {
		window->burst_sz_max = window->burst_data.sz;
	}

	memset(&(window->burst_data), 0, sizeof(struct fls_def_sensor_burst));
	window->burst_data.active = false;
}

/*
 * fls_ppe_event_burst_record()
 *	Processes a single PPE STC hardware burst event for the given window.
 *	Handles all burst flag combinations (OPEN, CLOSE, OPEN_CLOSE, CLOSE_OPEN)
 *	both when a burst is already active from a previous window and when no
 *	prior burst is open. Also performs a silent-close check: if the time
 *	since the last flow packet exceeds long_intvl, the burst is force-closed.
 */
static void __maybe_unused fls_ppe_event_burst_record(struct fls_def_sensor_window *window, struct ppe_stc_fls_counter *flow_stats, uint32_t long_intvl)
{
	bool check_silent_close = false;

	/*
	 * Skip only when there are no packets AND no burst is currently active.
	 * A burst event (open/close) can occur with a single packet, so the
	 * threshold is 0, not 2.  When matched_pkts == 0 but a burst IS active
	 * we must still enter the NONE path to advance burst_data.elapsed across
	 * the window boundary — skipping would under-count the burst duration.
	 */
	if (flow_stats->matched_pkts == 0 && !window->burst_data.active) {
		return;
	}

	/*
	 * If previous window had open and the burst is active, the following cases need
	 * to be considered in the current window
	 * Case1: Current window has no burst event (FLS_BURST_FLAG_NONE)
	 * Case2: Current window has close_open (FLS_BURST_FLAG_CLOSE_OPEN)
	 * Case3: Current Window has only open (FLS_BURST_FLAG_OPEN)
	 * Case4: Current Window has Open Close (FLS_BURST_FLAG_OPEN_CLOSE)
	 * Case5: Current Window has only close (FLS_BURST_FLAG_CLOSE)
	 */
	if (window->burst_data.active) {
		/*
		 * Burst NONE case: no open/close event in the current window
		 */
		if (flow_stats->burst_flags == FLS_BURST_FLAG_NONE) {
			/*
			 * Burst is ongoing but no open/close event in this sampling window.
			 * Accumulate all bytes into the active burst.
			 *
			 * Duration accounting for cross-window bursts:
			 * burst_timestamp and flow_timestamp are window-relative (0..window_sz).
			 * We cannot subtract start (from a prior window) from flow_timestamp
			 * (current window) — they are not in the same time base.
			 *
			 * On the first NONE window after the open window:
			 *   elapsed += (window_sz - start)  [remainder of the open window]
			 *   start = 0  [signal: burst was running at start of current window]
			 * On subsequent NONE windows (start already 0):
			 *   elapsed += window_sz  [full window contribution]
			 * At close time: dur = elapsed + close_ts.
			 */
			FLS_TRACE("burst_record: NONE (active) window %p sz accumulate %lld\n",
					window, flow_stats->matched_bytes);
			window->burst_data.sz += flow_stats->matched_bytes;
			if (window->burst_data.start > 0) {
				/* First carry-over: account for remainder of the open window */
				window->burst_data.elapsed += (uint64_t)(fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD] *
										NSEC_PER_MSEC) - window->burst_data.start;
				window->burst_data.start = 0;
			} else {
				/* Subsequent NONE windows: full window elapsed */
				window->burst_data.elapsed += (uint64_t)fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD] *
										NSEC_PER_MSEC;
			}
			window->burst_data.last = flow_stats->flow_timestamp;
		} else if (flow_stats->burst_flags == FLS_BURST_FLAG_CLOSE_OPEN) {
			FLS_TRACE("burst_record: CLOSE_OPEN (active) window %p\n", window);
			window->burst_data.sz += (flow_stats->matched_bytes - flow_stats->burst_oc_bytes);
			/*
			 * burst_timestamp is the OPEN time of the new burst (last event for
			 * CLOSE_OPEN).  The old burst opened in a prior window so start is
			 * window-relative to that window — not comparable to burst_timestamp.
			 * If elapsed > 0 the burst already spanned at least one full window;
			 * burst_close() will use elapsed + burst_timestamp as the duration.
			 * If elapsed == 0 the burst opened and closed within adjacent windows;
			 * set elapsed = (window_sz - start) so burst_close() computes
			 * elapsed + burst_timestamp correctly.
			 * burst_open() will reset elapsed to 0 for the new burst.
			 */
			if (window->burst_data.elapsed == 0)
				window->burst_data.elapsed = (uint64_t)(fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD] *
										NSEC_PER_MSEC) - window->burst_data.start;
			window->burst_data.start = 0;
			fls_ppe_event_burst_close(window, flow_stats->burst_timestamp);
			fls_ppe_event_burst_open(&window->burst_data, flow_stats);
			check_silent_close = true;
		} else if (flow_stats->burst_flags == FLS_BURST_FLAG_OPEN) {
			FLS_TRACE("burst_record: OPEN (active) window %p sz accumulate %lld\n",
					window, flow_stats->matched_bytes);
			window->burst_data.sz += flow_stats->matched_bytes;
			/*
			 * burst_timestamp is the OPEN time (current window, 0..window_sz).
			 * The burst was already active from a prior window; accumulate
			 * elapsed so that a subsequent close in this or a later window
			 * can compute the correct total duration.
			 */
			if (window->burst_data.elapsed == 0) {
				/* First carry-over from the open window */
				window->burst_data.elapsed = (uint64_t)(fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD] *
										NSEC_PER_MSEC) - window->burst_data.start;
				window->burst_data.start = 0;
			} else {
				/* Already carried over; add another full window */
				window->burst_data.elapsed += (uint64_t)fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD] *
										NSEC_PER_MSEC;
			}
			window->burst_data.last = flow_stats->burst_timestamp;
			check_silent_close = true;
		} else if (flow_stats->burst_flags == FLS_BURST_FLAG_OPEN_CLOSE) {
			FLS_TRACE("burst_record: OPEN_CLOSE (active) window %p\n", window);
			window->burst_data.sz += flow_stats->matched_bytes - flow_stats->burst_oc_bytes;
			/*
			 * burst_timestamp is the CLOSE time (last event for OPEN_CLOSE).
			 * The burst opened in a prior window; start is window-relative to
			 * that window and cannot be subtracted from burst_timestamp (current
			 * window).  Ensure elapsed accounts for the prior window remainder
			 * so burst_close() computes dur = elapsed + burst_timestamp.
			 */
			if (window->burst_data.elapsed == 0)
				window->burst_data.elapsed = (uint64_t)(fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD] *
										NSEC_PER_MSEC) - window->burst_data.start;
			window->burst_data.start = 0;
			window->burst_data.last = flow_stats->burst_timestamp;
			fls_ppe_event_burst_close(window, flow_stats->burst_timestamp);
			/*
			 * The OPEN_CLOSE flag means a new burst also opened and closed
			 * within this same 600ms window.  The old cross-window burst has
			 * just been closed above; now record the new burst.
			 * burst_oc_bytes is the byte count of the new burst.
			 * Use 0 as the open timestamp (best approximation — the hardware
			 * only reports the close timestamp for OPEN_CLOSE) and
			 * burst_timestamp as the close timestamp so the duration is
			 * non-zero.
			 */
			window->burst_data.start = 0;
			window->burst_data.elapsed = 0;
			window->burst_data.last = flow_stats->burst_timestamp;
			window->burst_data.sz = flow_stats->burst_oc_bytes;
			window->burst_data.active = true;
			fls_ppe_event_burst_close(window, flow_stats->burst_timestamp);
		} else if (flow_stats->burst_flags == FLS_BURST_FLAG_CLOSE) {
			FLS_TRACE("burst_record: CLOSE (active) window %p\n", window);
			window->burst_data.sz += (flow_stats->matched_bytes - flow_stats->burst_oc_bytes);
			/*
			 * burst_timestamp is the CLOSE time (current window, 0..window_sz).
			 * The burst opened in a prior window; start is window-relative to
			 * that window.  Ensure elapsed accounts for the prior window remainder
			 * so burst_close() computes dur = elapsed + burst_timestamp.
			 */
			if (window->burst_data.elapsed == 0)
				window->burst_data.elapsed = (uint64_t)(fls_config_window_sz[FLS_DEF_SENSOR_WINDOW_MD] *
										NSEC_PER_MSEC) - window->burst_data.start;
			window->burst_data.start = 0;
			window->burst_data.last = flow_stats->burst_timestamp;
			fls_ppe_event_burst_close(window, flow_stats->burst_timestamp);
			return;
		}

		if (check_silent_close && long_intvl) {
			/*
			 * Silent-close check for CLOSE_OPEN and OPEN cases.
			 * Both burst_data.last (burst_timestamp) and flow_timestamp
			 * are relative to the current 600ms window, so the delta
			 * is the time from the last burst event to the last packet
			 * seen in this window. If that gap exceeds long_intvl the
			 * burst has gone idle — force-close it.
			 */
			uint64_t delta = ((ktime_t)flow_stats->flow_timestamp >= window->burst_data.last)
				? ((ktime_t)flow_stats->flow_timestamp - window->burst_data.last) : 0;
			if (delta >= (uint64_t)long_intvl * NSEC_PER_MSEC) {
				FLS_TRACE("burst_record: silent close triggered (active) window %p delta %llu long_intvl %u ms\n",
						window, delta, long_intvl);
				fls_ppe_event_burst_close(window, flow_stats->flow_timestamp);
			}
		}

		return;
	}

	/*
	 * Case when this is the first open for the window
	 */
	if (flow_stats->burst_flags == FLS_BURST_FLAG_OPEN) {
		FLS_TRACE("burst_record: first OPEN window %p sz %d\n",
				window, flow_stats->burst_is_bytes);
		window->burst_data.start = flow_stats->burst_timestamp;
		window->burst_data.last = flow_stats->burst_timestamp;
		window->burst_data.sz = flow_stats->burst_oc_bytes;
		window->burst_data.elapsed = 0;
		window->burst_data.active = true;
		/*
		 * Silent-close check: the burst opened and may have already
		 * gone idle within this same sampling window.  If the gap
		 * from burst_timestamp to the last packet (flow_timestamp)
		 * exceeds long_intvl, close it immediately.
		 */
		if (long_intvl) {
			uint64_t delta = ((ktime_t)flow_stats->flow_timestamp >= window->burst_data.last)
				? ((ktime_t)flow_stats->flow_timestamp - window->burst_data.last) : 0;
			if (delta >= (uint64_t)long_intvl * NSEC_PER_MSEC) {
				FLS_TRACE("burst_record: silent close triggered (first OPEN) window %p delta %llu long_intvl %u ms\n",
						window, delta, long_intvl);
				fls_ppe_event_burst_close(window, flow_stats->flow_timestamp);
			}
		}
		return;
	}

	/*
	 * Burst close only
	 */
	if (flow_stats->burst_flags == FLS_BURST_FLAG_CLOSE) {
		FLS_TRACE("burst_record: CLOSE only (no prior open) window %p\n", window);
		fls_ppe_event_burst_close(window, flow_stats->burst_timestamp);
		return;
	}

	/*
	 * Burst close open case with no open in previous sampling window
	 */
	if (flow_stats->burst_flags == FLS_BURST_FLAG_CLOSE_OPEN) {
		FLS_TRACE("burst_record: CLOSE_OPEN (no prior open) window %p\n", window);
		fls_ppe_event_burst_close(window, flow_stats->burst_timestamp);
		fls_ppe_event_burst_open(&window->burst_data, flow_stats);
		/*
		 * Silent-close check: after the re-open, verify the new burst
		 * has not already gone idle within this sampling window.
		 */
		if (long_intvl) {
			uint64_t delta = ((ktime_t)flow_stats->flow_timestamp >= window->burst_data.last)
				? ((ktime_t)flow_stats->flow_timestamp - window->burst_data.last) : 0;
			if (delta >= (uint64_t)long_intvl * NSEC_PER_MSEC) {
				FLS_TRACE("burst_record: silent close triggered (CLOSE_OPEN) window %p delta %llu long_intvl %u ms\n",
						window, delta, long_intvl);
				fls_ppe_event_burst_close(window, flow_stats->flow_timestamp);
			}
		}
		return;
	}

	/*
	 * Burst open-close case, burst timestamp is for close. Previous HW sampling window does not have
	 * open
	 */
	if (flow_stats->burst_flags == FLS_BURST_FLAG_OPEN_CLOSE) {
		FLS_TRACE("burst_record: OPEN_CLOSE (no prior open) window %p sz %lld\n",
				window, flow_stats->matched_bytes - flow_stats->burst_oc_bytes);
		/*
		 * burst_timestamp is the CLOSE time (last event for OPEN_CLOSE).
		 * The open happened earlier in this 600ms window but we have no
		 * separate open timestamp.  Use 0 (window start) as the best
		 * approximation so dur = burst_timestamp - 0 is non-zero.
		 * Setting start = burst_timestamp would make dur = 0.
		 */
		window->burst_data.start = 0;
		window->burst_data.elapsed = 0;
		window->burst_data.last  = flow_stats->burst_timestamp;
		window->burst_data.sz = (flow_stats->matched_bytes - flow_stats->burst_oc_bytes);
		window->burst_data.active = true;
		fls_ppe_event_burst_close(window, flow_stats->burst_timestamp);
		return;
	}
}

/*
 * fls_ppe_event_ipat_record()
 *	Accumulates inter-packet arrival time (IPAT) statistics from the PPE STC
 *	hardware into the large window of the given sample. On the first call,
 *	values are initialized directly; on subsequent calls, the sum is
 *	accumulated and min/max are tracked.
 *
 * TODO: Fix this for XL and XXL samples, as IAT doesn't have memory across
 *	 2 sampling events.
 */
static void fls_ppe_event_ipat_record(struct fls_def_sensor_sample *sample, struct ppe_stc_fls_counter *flow_stats)
{
	/*
	 * Need at least 2 packets in this window to have a valid IAT.
	 */
	if (flow_stats->matched_pkts < 2) {
		return;
	}

	/*
	 * First IPAT accumulation for this sample: initialize running stats directly.
	 * bytes_record runs before ipat_record and has already set packets to
	 * matched_pkts for the first CB, so packets == matched_pkts is a reliable
	 * "first call" sentinel that avoids the delta_max==0 false-positive when
	 * the hardware reports a genuine zero inter-arrival time.
	 */
	if (sample->window[FLS_DEF_SENSOR_WINDOW_LG].packets == flow_stats->matched_pkts) {
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_sum = (uint64_t)flow_stats->packet_iat_sum;
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_min = (uint64_t)flow_stats->packet_iat_min;
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_max = (uint64_t)flow_stats->packet_iat_max;
		return;
	}

	sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_sum += ((uint64_t)flow_stats->packet_iat_sum);

	if ((uint64_t)flow_stats->packet_iat_min < sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_min) {
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_min = (uint64_t)flow_stats->packet_iat_min;
	}

	if ((uint64_t)flow_stats->packet_iat_max > sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_max) {
		sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_max = (uint64_t)flow_stats->packet_iat_max;
	}
}

/*
 * fls_ppe_event_window_close()
 *	Closes a sensor window by marking it inactive and snapshotting the
 *	accumulated byte, packet, and IPAT statistics from the large window of
 *	the sample into the target window. Also finalizes any open burst via
 *	fls_ppe_event_burst_close().
 */
static void fls_ppe_event_window_close(struct fls_def_sensor_sample *sample, struct fls_def_sensor_window *window, struct ppe_stc_fls_counter *flow_stats)
{
	FLS_TRACE("window_close: sample %p window %p pkts %u bytes %u\n",
			sample, window, sample->window[FLS_DEF_SENSOR_WINDOW_LG].packets,
			sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes);
	window->open = false;
	window->packets = sample->window[FLS_DEF_SENSOR_WINDOW_LG].packets;
	window->bytes = sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes;
	window->bytes_min = sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_min;
	window->bytes_max = sample->window[FLS_DEF_SENSOR_WINDOW_LG].bytes_max;
	window->delta_sum = sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_sum;
	window->delta_min = sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_min;
	window->delta_max = sample->window[FLS_DEF_SENSOR_WINDOW_LG].delta_max;
	/*
	 * Burst stats are accumulated only on WINDOW_LG via fls_ppe_event_burst_record.
	 * Copy them into the target window (MD or LG) so that all windows in the
	 * DEF event carry valid burst data for VI/VO classification.
	 * For the LG window this is a self-copy (window == &sample->window[LG]).
	 */
	window->bursts        = sample->window[FLS_DEF_SENSOR_WINDOW_LG].bursts;
	window->burst_sz_sum  = sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_sz_sum;
	window->burst_sz_min  = sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_sz_min;
	window->burst_sz_max  = sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_sz_max;
	window->burst_dur_sum = sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_dur_sum;
	window->burst_dur_min = sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_dur_min;
	window->burst_dur_max = sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_dur_max;
	window->burst_data    = sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_data;
	fls_ppe_event_burst_close(window, flow_stats->flow_timestamp);
}

/*
 * struct fls_ppe_evict_work
 *	Deferred PPE STC eviction request.
 */
struct fls_ppe_evict_work {
	struct work_struct work;
	void *conn;		/* Opaque handle, only compared by the PPE driver */
};

/*
 * fls_ppe_event_evict_work_fn()
 *	Evicts the flow from the PPE STC block from process context.
 */
static void fls_ppe_event_evict_work_fn(struct work_struct *work)
{
	struct fls_ppe_evict_work *ew = container_of(work, struct fls_ppe_evict_work, work);

	ppe_stc_evict_sawf_counter(ew->conn);
	kfree(ew);
}

/*
 * fls_ppe_event_evict_defer()
 *	Schedules eviction of a flow from the PPE STC block. The stats callback
 *	runs from the STC polling hrtimer, and ppe_stc_evict_sawf_counter() may
 *	hrtimer_cancel() that same timer when the last flow is removed, which
 *	would deadlock if called inline. Defer it to a workqueue instead.
 */
static void fls_ppe_event_evict_defer(struct fls_conn *conn)
{
	struct fls_ppe_evict_work *ew = kmalloc(sizeof(*ew), GFP_ATOMIC);

	if (!ew || !fls_ppe_evict_wq) {
		kfree(ew);
		FLS_WARN("%p unable to allocate PPE STC evict work\n", conn);
		return;
	}

	INIT_WORK(&ew->work, fls_ppe_event_evict_work_fn);
	ew->conn = conn;
	queue_work(fls_ppe_evict_wq, &ew->work);
}

/*
 * fls_ppe_stc_check_stop_condition()
 *	Checks whether the HWM has been exceeded in either direction for the
 *	current PPE STC window and, if so, flags the direction(s) and requests
 *	eviction of the flow from the PPE STC block.
 *
 *	Orig and reply are tracked independently via their own connection flags.
 *	Statistics are disabled for the whole connection once either is set.
 */
static bool fls_ppe_stc_check_stop_condition(struct fls_conn *conn, struct fls_conn_cmn *cmn,
		struct ppe_stc_fls_counter *flow_stats, struct ppe_stc_fls_counter *return_stats)
{
	bool orig_exceeded, reply_exceeded;

	if ((cmn->orig->flags | cmn->reply->flags) & PPE_FLS_CONNECTION_FLAG_HWM_EXCEEDED)
		return true;

	orig_exceeded = (fls_config_bytes_hwm && flow_stats->matched_bytes > fls_config_bytes_hwm) ||
			(fls_config_pkts_hwm && flow_stats->matched_pkts > fls_config_pkts_hwm);
	reply_exceeded = (fls_config_bytes_hwm && return_stats->matched_bytes > fls_config_bytes_hwm) ||
			 (fls_config_pkts_hwm && return_stats->matched_pkts > fls_config_pkts_hwm);

	if (likely(!orig_exceeded && !reply_exceeded))
		return false;

	FLS_WARN("%p HWM exceeded (orig: %d reply: %d), disabling statistics.\n",
		cmn->orig, orig_exceeded, reply_exceeded);
	if (orig_exceeded)
		cmn->orig->flags |= PPE_FLS_CONNECTION_FLAG_HWM_EXCEEDED;
	if (reply_exceeded)
		cmn->reply->flags |= PPE_FLS_CONNECTION_FLAG_HWM_EXCEEDED;

	fls_ppe_event_evict_defer(conn);
	return true;
}

/*
 * fls_ppe_event_rt_samples()
 *	Handler for when windows of windowed samples expire
 */
static void fls_ppe_event_rt_samples(struct fls_ppe_gbl_data *g_ppe_fls, struct fls_conn *conn,
		struct fls_def_sensor_sample *orig_sample, struct fls_def_sensor_sample *reply_sample,
		struct ppe_stc_fls_counter *flow_stats, struct ppe_stc_fls_counter *return_stats,
		bool *max_events_hit)
{
	struct fls_conn_cmn *cmn;
	uint32_t window_index = 0;

	/*
	 * Fetch conn_cmn first so we can read the per-connection rt_flags.
	 */
	cmn = conn->cmn;
	if (unlikely(!cmn || !cmn->orig || !cmn->reply)) {
		FLS_TRACE("Invalid cmn state for conn %p\n", conn);
		atomic_inc(&g_ppe_fls->fls_ppe_gbl_exception_counters[FLS_PPE_GBL_EXCEPTION_INVALID_CMN_STATE]);
		atomic_inc(&conn->fls_ppe_conn_exception_counters[FLS_PPE_CONN_EXCEPTION_INVALID_CMN_STATE]);
		return;
	}

	/*
	 * Determine which window size triggered the CB using per-connection
	 * rt_flags so that concurrent connections do not corrupt each other.
	 */
	if (cmn->rt_flags & FLS_DEF_SENSOR_WINDOW_FLAG_SM) {
		window_index = 0;
	} else if (cmn->rt_flags & FLS_DEF_SENSOR_WINDOW_FLAG_MD) {
		window_index = FLS_DEF_SENSOR_WINDOW_MD;
	} else if (cmn->rt_flags & FLS_DEF_SENSOR_WINDOW_FLAG_LG){
		window_index = FLS_DEF_SENSOR_WINDOW_LG;
	} else {
		FLS_TRACE("Invalid flags fed to window_timer_callback\n");
		atomic_inc(&g_ppe_fls->fls_ppe_gbl_exception_counters[FLS_PPE_GBL_EXCEPTION_INVALID_RT_FLAGS]);
		atomic_inc(&conn->fls_ppe_conn_exception_counters[FLS_PPE_CONN_EXCEPTION_INVALID_RT_FLAGS]);
		return;
	}

	/*
	 * Only close a window for a given direction if that direction actually
	 * delivered packets in this 600ms hardware window.  If matched_pkts==0
	 * the accumulator (window[LG]) was not updated by bytes_record or
	 * ipat_record, so calling window_close would snapshot stale data from
	 * the previous CB into the target slot.  For the LG window (self-copy)
	 * this makes window[2] contain only CB1 data divided by 1200ms —
	 * exactly half the CB1 rate — which the RF model reads as voice silence
	 * suppression and votes VOICE.  Skip window_close per-direction so each
	 * direction is handled independently: a silent DL does not corrupt the
	 * DL window even when UL is still active, and vice versa.
	 */

	/*
	 * Accumulate burst data into the DEF sample large window before
	 * window_close() snapshots it.  burst_record() is not called from the
	 * main callback for DEF samples (only for XL/XXL), so without this
	 * call DEF events would always carry zero burst statistics.
	 */
	if (fls_config_burst) {
		if (flow_stats->matched_pkts > 0 ||
		    orig_sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_data.active)
			fls_ppe_event_burst_record(
				&orig_sample->window[FLS_DEF_SENSOR_WINDOW_LG],
				flow_stats, fls_config_burst_long_intvl[FLS_DEF_SENSOR_WINDOW_MD]);
		if (return_stats->matched_pkts > 0 ||
		    reply_sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_data.active)
			fls_ppe_event_burst_record(
				&reply_sample->window[FLS_DEF_SENSOR_WINDOW_LG],
				return_stats, fls_config_burst_long_intvl[FLS_DEF_SENSOR_WINDOW_MD]);
	}

	if (flow_stats->matched_pkts == 0) {
		FLS_TRACE("rt_samples: zero orig pkts, skipping orig window_close window_index=%u\n", window_index);
	} else if (orig_sample->window[window_index].open) {
		fls_ppe_event_window_close(orig_sample, &orig_sample->window[window_index], flow_stats);
	} else {
		FLS_TRACE("%p Invalid Window Close Call, window_index: %u\n", cmn->orig, window_index);
		atomic_inc(&g_ppe_fls->fls_ppe_gbl_exception_counters[FLS_PPE_GBL_EXCEPTION_INVALID_WINDOW_CLOSE]);
		atomic_inc(&cmn->orig->fls_ppe_conn_exception_counters[FLS_PPE_CONN_EXCEPTION_INVALID_WINDOW_CLOSE]);
	}

	if (return_stats->matched_pkts == 0) {
		FLS_TRACE("rt_samples: zero reply pkts, skipping reply window_close window_index=%u\n", window_index);
	} else if (reply_sample->window[window_index].open) {
		fls_ppe_event_window_close(reply_sample, &reply_sample->window[window_index], return_stats);
	} else {
		FLS_TRACE("%p Invalid Reply Window Close Call, window_index: %u\n", cmn->reply, window_index);
		atomic_inc(&g_ppe_fls->fls_ppe_gbl_exception_counters[FLS_PPE_GBL_EXCEPTION_INVALID_WINDOW_CLOSE]);
		atomic_inc(&cmn->reply->fls_ppe_conn_exception_counters[FLS_PPE_CONN_EXCEPTION_INVALID_WINDOW_CLOSE]);
	}

	fls_ppe_stc_check_stop_condition(conn, cmn, flow_stats, return_stats);

	/*
	 * If the largest sample has closed start a new one
	 */
	if (window_index == FLS_DEF_SENSOR_WINDOW_LG) {
		/*
		 * Advance to the next sample slot now that all windows
		 * of the current sample have been closed.
		 */
		uint32_t next_index = cmn->orig->stats.isd.sample_index + 1;

		/*
		 * If neither direction accumulated any packets across both CBs
		 * of this sample (window[LG].packets == 0 for both orig and
		 * reply), the sample slot carries no useful data.  Reuse the
		 * same slot rather than advancing to the next one so that the
		 * event is only sent once all 5 slots contain real traffic.
		 *
		 * No explicit reset is needed: window_close was already skipped
		 * for both CBs (matched_pkts==0 guard), so window[LG].open is
		 * still TRUE and window[LG].packets is still 0.  bytes_record
		 * uses packets==0 as its re-initialisation sentinel, so the
		 * next CB will start a clean accumulation automatically.
		 * window[MD] is re-opened below; window[LG] is still open.
		 */
		if (orig_sample->window[FLS_DEF_SENSOR_WINDOW_LG].packets == 0 &&
		    reply_sample->window[FLS_DEF_SENSOR_WINDOW_LG].packets == 0) {
			FLS_TRACE("rt_samples: empty sample, reusing slot %u\n",
					cmn->orig->stats.isd.sample_index);
			/*
			 * The MD window was already closed by the prior CB (first of
			 * the two-CB pair for this sample).  Re-open it so the next
			 * CB pair can close it cleanly without hitting the "Invalid
			 * Window Close" exception path.  The LG window was never
			 * closed (window_close was skipped for both directions), so
			 * it is still open.
			 *
			 * Keep rt_flags at FLAG_LG so the next CB closes the LG
			 * window.  Resetting to FLAG_MD (via FLS_DEF_SENSOR_WINDOW_MIN)
			 * would cause the state machine to try closing MD again on the
			 * next CB — hitting the "Invalid Window Close" path — and then
			 * advance to LG, find it empty again, and loop indefinitely,
			 * producing 18+ second gaps when one direction is silent.
			 */
			orig_sample->window[FLS_DEF_SENSOR_WINDOW_MD].open = true;
			reply_sample->window[FLS_DEF_SENSOR_WINDOW_MD].open = true;
			cmn->rt_flags = FLS_DEF_SENSOR_WINDOW_FLAG_LG;
			return;
		}

		/*
		 * Handling if we have fully filled an event
		 */
		if (fls_config_sample_count > 0 && next_index >= fls_config_sample_count) {
			/*
			 * All sample slots are filled: send the DEF event and
			 * reset the index to start a fresh round of samples.
			 */
			ktime_t now = ktime_get_boottime();
			FLS_TRACE("rt_samples: creating DEF event conn %p events %u\n",
					cmn->orig, cmn->orig->stats.isd.events + 1);
			fls_def_sensor_event_create(cmn->orig, now, FLS_RFS_EVENT_TYPE_DEF);
			atomic_inc(&g_ppe_fls->fls_ppe_gbl_counters[FLS_PPE_GBL_TOTAL_DEF_EVENTS]);
			atomic_inc(&cmn->orig->fls_ppe_conn_counters[FLS_PPE_CONN_RT_DEF_EVENT_CREATED]);
			atomic_inc(&cmn->reply->fls_ppe_conn_counters[FLS_PPE_CONN_RT_DEF_EVENT_CREATED]);
			cmn->orig->stats.isd.events++;
			cmn->reply->stats.isd.events++;

			/*
			 * Same as the SFE window timer: once a non-negative max event
			 * count is reached, disable stats collection for this connection.
			 */
			if ((fls_config_max_events >= 0) && (cmn->orig->stats.isd.events >= fls_config_max_events)) {
				FLS_TRACE("Exceeded max event count, disabling connection %p\n", cmn->orig);
				atomic_inc(&cmn->orig->fls_conn_exception_counters[FLS_CONN_SENSOR_MAX_EVENT_EXCEEDED]);
				atomic_inc(&cmn->reply->fls_conn_exception_counters[FLS_CONN_SENSOR_MAX_EVENT_EXCEEDED]);
				cmn->orig->flags &= ~PPE_FLS_CONNECTION_FLAG_DEF_ENABLE;
				cmn->reply->flags &= ~PPE_FLS_CONNECTION_FLAG_DEF_ENABLE;
				*max_events_hit = true;
				return;
			}

			next_index = 0;
		}

		cmn->orig->stats.isd.sample_index = next_index;
		cmn->reply->stats.isd.sample_index = next_index;
		window_index = FLS_DEF_SENSOR_WINDOW_MIN;
	} else {
		window_index++;
	}

	FLS_TRACE("rt_samples: updated rt_flags 0x%x (window_index %u)\n",
			(1 << window_index), window_index);
	cmn->rt_flags = (1 << window_index);
}

/*
 * fls_ppe_event_xl_xxl_samples()
 *	Increments the shared XL/XXL packet counter and, when the counter reaches
 *	the configured XL or XXL threshold, finalizes any open burst and creates
 *	an XL or XXL event respectively. The counter is reset to zero after an
 *	XXL event is generated so the cycle restarts.
 */
static void fls_ppe_event_xl_xxl_samples(struct fls_ppe_gbl_data *g_ppe_fls, struct fls_conn *conn,
		struct fls_def_sensor_sample *orig_xxl_sample, struct fls_def_sensor_sample *reply_xxl_sample,
		struct fls_def_sensor_sample *orig_xl_sample, struct fls_def_sensor_sample *reply_xl_sample,
		struct ppe_stc_fls_counter *flow_stats, struct ppe_stc_fls_counter *return_stats)
{
	struct fls_conn_cmn *cmn;
	ktime_t now;

	cmn = conn->cmn;
	if (unlikely(!cmn || !cmn->orig || !cmn->reply)) {
		FLS_TRACE("xl_xxl_samples: invalid cmn state for conn %p\n", conn);
		atomic_inc(&g_ppe_fls->fls_ppe_gbl_exception_counters[FLS_PPE_GBL_EXCEPTION_INVALID_CMN_STATE]);
		atomic_inc(&conn->fls_ppe_conn_exception_counters[FLS_PPE_CONN_EXCEPTION_INVALID_CMN_STATE]);
		return;
	}

	now = ktime_get_boottime();
	atomic_inc(&cmn->xl_xxl_count);

	if (fls_config_burst) {
		if (flow_stats->burst_flags == FLS_BURST_FLAG_NONE) {
			/*
			 * No burst event this window. Skip only if no burst is currently
			 * active — if one is active, fall through so burst_record() can
			 * accumulate bytes and perform the silent-close check.
			 */
			if (!orig_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_data.active &&
			    !reply_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_data.active &&
			    !orig_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_data.active &&
			    !reply_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].burst_data.active) {
				FLS_TRACE("xl_xxl_samples: burst_flags NONE, no active burst, skipping conn %p\n", conn);
				goto out;
			}
			FLS_TRACE("xl_xxl_samples: burst_flags NONE, active burst present, continuing conn %p\n", conn);
		}

		if (orig_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open) {
			fls_ppe_event_burst_record(&orig_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG], flow_stats, fls_config_xxl_long);
		}
		if (reply_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open) {
			fls_ppe_event_burst_record(&reply_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG], return_stats, fls_config_xxl_long);
		}

		if (orig_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open) {
			FLS_TRACE("reply_xxl_sample_for_window:%p\n", &orig_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG]);
			fls_ppe_event_burst_record(&orig_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG], flow_stats, fls_config_xxl_long);
		}

		if (reply_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open) {
			FLS_TRACE("reply_xxl_sample_for_window:%p\n", &reply_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG]);
			fls_ppe_event_burst_record(&reply_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG], return_stats, fls_config_xxl_long);
		}
	}

out:
	FLS_TRACE("xl_xxl_samples: conn %p xl_xxl_count %d xl_max %u xxl_max %u\n",
			conn, atomic_read(&cmn->xl_xxl_count),
			gbl_ppe_fls.xl_count_iter, gbl_ppe_fls.xxl_count_iter);
	if (atomic_read(&cmn->xl_xxl_count) == gbl_ppe_fls.xl_count_iter) {
		/*
	 	 * No need to invoke window_close function
	 	 * since WINDOW_LG itself is used for X large samples.
		 */
		if (fls_config_burst) {
			/*
			 * Always close any active burst at XL event time regardless
			 * of matched_pkts.  A silent direction (matched_pkts==0) may
			 * still have an active burst that must be finalised so the XL
			 * event carries correct burst stats.  burst_close() is safe
			 * to call on an inactive burst — it just resets burst_data.
			 * Matches fls_def_sensor.c which closes unconditionally.
			 */
			fls_ppe_event_burst_close(&orig_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG], flow_stats->flow_timestamp);
			fls_ppe_event_burst_close(&reply_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG], return_stats->flow_timestamp);
		}

		now = ktime_get_boottime();
		FLS_TRACE("xl_xxl_samples: creating XL event conn %p\n", cmn->orig);
		fls_def_sensor_event_create(cmn->orig, now, FLS_RFS_EVENT_TYPE_XL);
		atomic_inc(&g_ppe_fls->fls_ppe_gbl_counters[FLS_PPE_GBL_TOTAL_XL_EVENTS]);
		atomic_inc(&cmn->orig->fls_ppe_conn_counters[FLS_PPE_CONN_XL_EVENT_CREATED]);
		atomic_inc(&cmn->reply->fls_ppe_conn_counters[FLS_PPE_CONN_XL_EVENT_CREATED]);
		fls_ppe_stc_check_stop_condition(conn, cmn, flow_stats, return_stats);
	}

	if (atomic_read(&cmn->xl_xxl_count) == gbl_ppe_fls.xxl_count_iter) {
		/*
	 	 * No need to invoke window_close function
	 	 * since WINDOW_LG itself is used for XX large samples.
		 */
		if (fls_config_burst) {
			/*
			 * Always close any active burst at XXL event time regardless
			 * of matched_pkts.  Same rationale as XL above.
			 */
			fls_ppe_event_burst_close(&orig_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG], flow_stats->flow_timestamp);
			fls_ppe_event_burst_close(&reply_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG], return_stats->flow_timestamp);
		}

		now = ktime_get_boottime();
		FLS_TRACE("xl_xxl_samples: creating XXL event conn %p, resetting count: %d now=%lld ms\n", cmn->orig, atomic_read(&cmn->xl_xxl_count), ktime_to_ms(now));
		fls_def_sensor_event_create(cmn->orig, now, FLS_RFS_EVENT_TYPE_XXL);
		atomic_inc(&g_ppe_fls->fls_ppe_gbl_counters[FLS_PPE_GBL_TOTAL_XXL_EVENTS]);
		atomic_inc(&cmn->orig->fls_ppe_conn_counters[FLS_PPE_CONN_XXL_EVENT_CREATED]);
		atomic_inc(&cmn->reply->fls_ppe_conn_counters[FLS_PPE_CONN_XXL_EVENT_CREATED]);
		fls_ppe_stc_check_stop_condition(conn, cmn, flow_stats, return_stats);
		atomic_set(&cmn->xl_xxl_count, 0);
	}
}

/*
 * fls_conn_ppe_stc_packet_cb()
 *	PPE STC per-packet callback invoked by the hardware for each sampled flow.
 *	On the first packet it initializes all sample windows. On every call it
 *	accumulates byte counts, IPAT statistics, and burst data into the active
 *	sample and XL/XXL windows, then drives the real-time and XL/XXL sample
 *	state machines.
 */
void fls_conn_ppe_stc_packet_cb(void *app_data, struct ppe_stc_fls_data *data)
{
	struct ppe_stc_fls_counter *flow_stats = &data->flow_cntr;
	struct ppe_stc_fls_counter *return_stats = &data->return_cntr;
	struct fls_conn *conn = (struct fls_conn *)app_data;
	struct fls_ppe_gbl_data *g_ppe_fls = &gbl_ppe_fls;
	struct fls_def_sensor_sample *xxl_sample;
	struct fls_def_sensor_sample *xl_sample;
	struct fls_def_sensor_sample *sample;
	struct fls_conn_cmn *cmn;
	struct fls_def_sensor_sample *reply_sample;
	struct fls_def_sensor_sample *reply_xxl_sample;
	struct fls_def_sensor_sample *reply_xl_sample;
	int i;
	ktime_t now;
	unsigned long irqflags;
	bool evict = false;
	bool max_events_hit = false;


	/*
	 * Dump ppe_stc_fls_data content for debugging.
	 */
	FLS_TRACE("ppe_stc_fls_data: src_ip=%pI4 dst_ip=%pI4 src_port=%u dst_port=%u protocol=%u ip_version=%u\n",
		data->src_ip, data->dst_ip, data->src_port, data->dst_port,
		data->protocol, data->ip_version);
	FLS_TRACE("ppe_stc_fls_data flow_cntr: pkts=%u bytes=%llu bytes_min=%u bytes_max=%u iat_min=%u iat_max=%u iat_sum=%u\n",
		data->flow_cntr.matched_pkts, data->flow_cntr.matched_bytes,
		data->flow_cntr.bytes_min, data->flow_cntr.bytes_max,
		data->flow_cntr.packet_iat_min, data->flow_cntr.packet_iat_max,
		data->flow_cntr.packet_iat_sum);
	FLS_TRACE("ppe_stc_fls_data flow_cntr: burst_oc_bytes=%u burst_is_bytes=%u burst_timestamp=%u flow_timestamp=%u burst_flags=0x%x\n",
		data->flow_cntr.burst_oc_bytes, data->flow_cntr.burst_is_bytes,
		data->flow_cntr.burst_timestamp, data->flow_cntr.flow_timestamp,
		data->flow_cntr.burst_flags);
	FLS_TRACE("ppe_stc_fls_data return_cntr: pkts=%u bytes=%llu bytes_min=%u bytes_max=%u iat_min=%u iat_max=%u iat_sum=%u\n",
		data->return_cntr.matched_pkts, data->return_cntr.matched_bytes,
		data->return_cntr.bytes_min, data->return_cntr.bytes_max,
		data->return_cntr.packet_iat_min, data->return_cntr.packet_iat_max,
		data->return_cntr.packet_iat_sum);
	FLS_TRACE("ppe_stc_fls_data return_cntr: burst_oc_bytes=%u burst_is_bytes=%u burst_timestamp=%u flow_timestamp=%u burst_flags=0x%x\n",
		data->return_cntr.burst_oc_bytes, data->return_cntr.burst_is_bytes,
		data->return_cntr.burst_timestamp, data->return_cntr.flow_timestamp,
		data->return_cntr.burst_flags);

	/*
	 * 1. The PPE driver does not skip the first sampling window of a new
	 *    flow, so the first CB may carry a partial window. It is discarded
	 *    here by the per-connection delay check (fls_config_delay) below.
	 * 2. HWM checks are handled by the PPE driver before invoking this CB.
	 */

	/*
	 * Hold fct.lock for the whole callback, not just the initial cmn
	 * read, to close the race with fls_conn_delete(): fls_conn_free_cmn()
	 * sets conn->cmn = NULL and kfree()s cmn/orig/reply while holding
	 * fct.lock. Unlocking right after the cmn re-read left every
	 * cmn->orig/cmn->reply dereference below unprotected, so a delete on
	 * another CPU could free them out from under this callback
	 * (use-after-free). None of the helpers called below sleep, allocate,
	 * or take another lock, so it is safe to hold fct.lock across all of
	 * them.
	 *
	 * This callback runs from softirq (BH) context: PPE STC's polling
	 * hrtimer is started with HRTIMER_MODE_REL_SOFT (ppe_drv_stc.c), not
	 * HRTIMER_MODE_REL. spin_lock_irqsave is still used rather than
	 * spin_lock_bh, since irqsave is always safe here and keeps this
	 * path consistent with fct.lock usage elsewhere.
	 */
	spin_lock_irqsave(&fct.lock, irqflags);
	cmn = conn->cmn;
	if (unlikely(!cmn)) {
		FLS_TRACE("NULL cmn for conn %p\n", conn);
		atomic_inc(&g_ppe_fls->fls_ppe_gbl_exception_counters[FLS_PPE_GBL_EXCEPTION_NULL_CMN]);
		atomic_inc(&conn->fls_ppe_conn_exception_counters[FLS_PPE_CONN_EXCEPTION_NULL_CMN]);
		spin_unlock_irqrestore(&fct.lock, irqflags);
		return;
	}

	/*
	 * Guard checks, mirroring fls_def_sensor_packet_cb() for SFE.
	 */
	if (fls_config_max_events == 0) {
		FLS_TRACE("%p Default sensor disabled.\n", conn);
		atomic_inc(&cmn->orig->fls_conn_exception_counters[FLS_CONN_EXCEPTION_DEFAULT_SENSOR_DISABLED]);
		atomic_inc(&cmn->reply->fls_conn_exception_counters[FLS_CONN_EXCEPTION_DEFAULT_SENSOR_DISABLED]);
		evict = true;
		goto out;
	}

	/*
	 * Statistics are disabled for the whole connection once either
	 * direction has exceeded the HWM.
	 */
	if (unlikely((cmn->orig->flags | cmn->reply->flags) & PPE_FLS_CONNECTION_FLAG_HWM_EXCEEDED)) {
		FLS_TRACE("%p HWM exceeded, Statistics disabled.\n", conn);
		atomic_inc(&cmn->orig->fls_conn_exception_counters[FLS_CONN_SENSOR_HWM_EXCEEDED]);
		atomic_inc(&cmn->reply->fls_conn_exception_counters[FLS_CONN_SENSOR_HWM_EXCEEDED]);
		goto out;
	}

	if (!(cmn->orig->flags & PPE_FLS_CONNECTION_FLAG_DEF_ENABLE) ||
	    !(cmn->reply->flags & PPE_FLS_CONNECTION_FLAG_DEF_ENABLE)) {
		FLS_TRACE("%p Statistics disabled.\n", conn);
		atomic_inc(&cmn->orig->fls_conn_exception_counters[FLS_CONN_EXCEPTION_DEFAULT_SENSOR_DISABLED]);
		atomic_inc(&cmn->reply->fls_conn_exception_counters[FLS_CONN_EXCEPTION_DEFAULT_SENSOR_DISABLED]);
		evict = true;
		goto out;
	}

	now = ktime_get_boottime();

	sample = &(cmn->orig->stats.isd.samples[cmn->orig->stats.isd.sample_index]);
	xl_sample = &(cmn->orig->stats.isd.xl_sample);
	xxl_sample = &(cmn->orig->stats.isd.xxl_sample);
	reply_sample = &(cmn->reply->stats.isd.samples[cmn->reply->stats.isd.sample_index]);
	reply_xxl_sample = &(cmn->reply->stats.isd.xxl_sample);
	reply_xl_sample = &(cmn->reply->stats.isd.xl_sample);

	/*
	 * Record the first callback time. This starts the per-connection
	 * delay period (fls_config_delay, in ms), as done by the SFE delay timer.
	 */
	if (!cmn->orig->stats.isd.first_packet_time) {
		atomic_inc(&conn->fls_ppe_conn_counters[FLS_PPE_CONN_FLOW_INIT]);
		cmn->orig->stats.isd.first_packet_time = now;
		cmn->reply->stats.isd.first_packet_time = now;
		fls_debug_print_conn_info(conn);
	}

	/*
	 * Bail from the callback if the delay period has not passed. PPE has no
	 * per-connection delay timer, so the elapsed time is checked on each CB.
	 */
	if (!(cmn->orig->flags & PPE_FLS_CONNECTION_FLAG_DELAY_FINISHED)) {
		if (ktime_to_ms(ktime_sub(now, cmn->orig->stats.isd.first_packet_time)) < fls_config_delay) {
			spin_unlock_irqrestore(&fct.lock, irqflags);
			return;
		}

		/*
		 * Handling delay is done
		 */
		FLS_INFO("%p Delay finished, starting data collection", cmn->orig);
		cmn->orig->flags |= PPE_FLS_CONNECTION_FLAG_DELAY_FINISHED;
		cmn->reply->flags |= PPE_FLS_CONNECTION_FLAG_DELAY_FINISHED;

		/*
		 * Set flags for default window data collection
		 */
		cmn->orig->stats.isd.sendevent = true;
		cmn->reply->stats.isd.sendevent = true;

		/*
		 * For XL and XXL samples, Only the last window is opened for data collection
		 */
		xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open = true;
		reply_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open = true;
		xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open = true;
		reply_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open = true;

		for (i = 0; i < FLS_CONFIG_MAX_SAMPLE_COUNT; i++) {
			int j;

			for (j = 0; j < FLS_CONFIG_WINDOWS; j++) {
				cmn->orig->stats.isd.samples[i].window[j].open = true;
				cmn->reply->stats.isd.samples[i].window[j].open = true;
			}
		}
		atomic_inc(&cmn->orig->fls_conn_counters[FLS_CONN_PER_CONN_DELAY_FINISHED]);
		atomic_inc(&cmn->reply->fls_conn_counters[FLS_CONN_PER_CONN_DELAY_FINISHED]);
	}

	/*
	 * Record window data, along with XXL/XL window if it is open.
	 */
	if (fls_config_bytes) {
		/*
		 * Update flow stats
		 */
		fls_ppe_event_bytes_record(sample, flow_stats);
		if (flow_stats->matched_pkts == 0)
			atomic_inc(&conn->fls_ppe_conn_counters[FLS_PPE_CONN_ZERO_PKT_CB]);
		else if (flow_stats->matched_pkts == 1)
			atomic_inc(&conn->fls_ppe_conn_counters[FLS_PPE_CONN_SINGLE_PKT_CB]);

		if (xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open)
			fls_ppe_event_bytes_record(xxl_sample, flow_stats);
		if (xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open)
			fls_ppe_event_bytes_record(xl_sample, flow_stats);

		/*
		 * Update return stats
		 */
		fls_ppe_event_bytes_record(reply_sample, return_stats);
		if (reply_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open)
			fls_ppe_event_bytes_record(reply_xxl_sample, return_stats);
		if (reply_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open)
			fls_ppe_event_bytes_record(reply_xl_sample, return_stats);
	}

	if (fls_config_ipat) {
		fls_ppe_event_ipat_record(sample, flow_stats);
		if (xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open)
			fls_ppe_event_ipat_record(xxl_sample, flow_stats);
		if (xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open)
			fls_ppe_event_ipat_record(xl_sample, flow_stats);

		fls_ppe_event_ipat_record(reply_sample, return_stats);
		if (reply_xxl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open)
			fls_ppe_event_ipat_record(reply_xxl_sample, return_stats);
		if (reply_xl_sample->window[FLS_DEF_SENSOR_WINDOW_LG].open)
			fls_ppe_event_ipat_record(reply_xl_sample, return_stats);
	}

	fls_ppe_event_rt_samples(g_ppe_fls, conn, sample, reply_sample, flow_stats, return_stats, &max_events_hit);
	atomic_inc(&conn->fls_ppe_conn_counters[FLS_PPE_CONN_PACKET_CB_INVOKED]);
	atomic_inc(&g_ppe_fls->fls_ppe_gbl_counters[FLS_PPE_GBL_TOTAL_PACKET_CBS]);
	if (max_events_hit) {
		evict = true;
		goto out;
	}

	fls_ppe_event_xl_xxl_samples(g_ppe_fls, conn,
			xxl_sample, reply_xxl_sample,
			xl_sample, reply_xl_sample,
			flow_stats, return_stats);

out:
	spin_unlock_irqrestore(&fct.lock, irqflags);

	if (evict) {
		fls_ppe_event_evict_defer(conn);
	}
}

/*
 * fls_ppe_event_init()
 *	Initializes the PPE STC event subsystem with default sensor configuration
 *	values and configures the PPE STC hardware via ppe_stc_config(). Per-connection
 *	state (initial rt_flags, xl_xxl_count) is set separately in fls_conn.c when
 *	each connection is created.
 */
bool fls_ppe_event_init(void)
{
	fls_config_delay = FLS_CONFIG_SENSOR_DELAY_DEF;
	fls_config_max_events = FLS_CONFIG_SENSOR_MAX_EVENTS_DEF;
	fls_config_bytes = 1;
	fls_config_ipat = 1;
	fls_config_stop_forever = 1;
	/*
	 * Evict on STOP_CMD in normal mode; keep the flow in the SAWF block in
	 * debug mode (max_events == -1) so it can be reclassified repeatedly.
	 */
	fls_config_ppe_stop_evict = (fls_config_max_events != -1);
	fls_config_bytes_hwm = 0;
	fls_config_pkts_hwm = 0;
	fls_config_burst = 1;
	fls_config_xxl_sz_threshold = 0;
	fls_config_xxl_short = 0;
	fls_config_xxl_long = 0;
	fls_config_xxl_window = 0;
	fls_config_xl_window = 0;
	fls_config_sample_count = FLS_CONFIG_MAX_SAMPLE_COUNT;

	fls_ppe_evict_wq = alloc_workqueue("fls_ppe_evict", WQ_UNBOUND, 1);
	if (!fls_ppe_evict_wq) {
		FLS_WARN("unable to allocate PPE evict workqueue\n");
		return false;
	}

	ppe_stc_config();
	FLS_TRACE("fls_ppe_event_init: complete xl_max %u xxl_max %u\n",
			gbl_ppe_fls.xl_count_iter, gbl_ppe_fls.xxl_count_iter);
	return true;
}

/*
 * fls_ppe_event_deinit()
 *	Unregisters FLS callbacks from PPE STC and releases all STC resources.
 *	Must be called before the FLS module is unloaded to prevent the hrtimer
 *	from firing into unmapped module text after rmmod.
 */
void fls_ppe_event_deinit(void)
{
	ppe_stc_unregister();

	/*
	 * Drain pending evict work while PPE STC is still configured, as the
	 * workers call ppe_stc_evict_sawf_counter().
	 */
	if (fls_ppe_evict_wq) {
		destroy_workqueue(fls_ppe_evict_wq);
		fls_ppe_evict_wq = NULL;
	}
	ppe_stc_deconfig();
	FLS_TRACE("fls_ppe_event_deinit: complete\n");
}
