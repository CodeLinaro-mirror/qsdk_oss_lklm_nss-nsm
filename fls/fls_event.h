/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#ifndef __FLS_EVENT_H
#define __FLS_EVENT_H

#include <linux/types.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include "fls_def_sensor.h"
#include "fls_sensor_manager.h"
#include "fls_rfs.h"

void fls_def_sensor_window_to_event_window(struct fls_def_sensor_window *orig_sw, struct fls_def_sensor_window *repl_sw, struct fls_def_event_window *ew);
void fls_def_sensor_event_create(struct fls_conn *conn, ktime_t time, enum fls_rfs_event_types type);
extern struct fls_event __percpu *per_cpu_event;
#endif
