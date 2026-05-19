/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2024 Intel Corporation
 *
 * HWS scheduling-log helper: allocates a VPU-accessible ring buffer,
 * registers it with the FW via VPU_JSM_MSG_HWS_SET_SCHEDULING_LOG, and
 * exposes the contents through debugfs at accel/0/sched_log.
 *
 * Used to decompose NPU firmware overhead into "FW pre-compute" (doorbell →
 * first tile start, op_type=1 / queue_new_work) and "FW post-compute" (last
 * tile done → KMD interrupt).  VPU timestamps are in the 38.4 MHz invariant
 * timer (26 ns/tick, DVFS-independent).
 */
#ifndef __IVPU_SCHED_LOG_H__
#define __IVPU_SCHED_LOG_H__

struct ivpu_device;

#if IS_ENABLED(CONFIG_DEBUG_FS)
int  ivpu_sched_log_enable(struct ivpu_device *vdev);
void ivpu_sched_log_disable(struct ivpu_device *vdev);
#else
static inline int  ivpu_sched_log_enable(struct ivpu_device *vdev) { return 0; }
static inline void ivpu_sched_log_disable(struct ivpu_device *vdev) {}
#endif /* CONFIG_DEBUG_FS */

#endif /* __IVPU_SCHED_LOG_H__ */
