/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#ifndef __FLS_COMPAT_H
#define __FLS_COMPAT_H

#include <linux/version.h>
#include <linux/hrtimer.h>
#include <net/route.h>

/*
 * fls_ip_route_output
 *	ip_route_output() gained a trailing scope argument in 6.10.
 */
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 10, 0))
#define fls_ip_route_output(net, daddr, saddr, tos, oif) \
	ip_route_output(net, daddr, saddr, tos, oif, 0)
#else
#define fls_ip_route_output(net, daddr, saddr, tos, oif) \
	ip_route_output(net, daddr, saddr, tos, oif)
#endif

/*
 * fls_hrtimer_setup
 *	hrtimer_init() was replaced by hrtimer_setup() in 6.15, which also
 *	takes the callback.
 */
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0))
#define fls_hrtimer_setup(timer, fn, clock, mode) \
	hrtimer_setup(timer, fn, clock, mode)
#else
static inline void fls_hrtimer_setup(struct hrtimer *timer,
				     enum hrtimer_restart (*fn)(struct hrtimer *),
				     clockid_t clock, enum hrtimer_mode mode)
{
	hrtimer_init(timer, clock, mode);
	timer->function = fn;
}
#endif

#endif /* __FLS_COMPAT_H */
