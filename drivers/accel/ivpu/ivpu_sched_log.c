// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024 Intel Corporation
 *
 * Allocates a 128 KB WC buffer in the NPU global address space, hands it to
 * the FW with VPU_JSM_MSG_HWS_SET_SCHEDULING_LOG (engine 0, host_ssid 0) and
 * exposes the resulting ring buffer via debugfs at accel/0/sched_log.
 *
 * Buffer layout (all 32-byte structs):
 *   [0]                vpu_hws_log_buffer_header  (first_free_entry_index,
 *                                                  wraparound_count, num_of_entries)
 *   [1 .. num_entries] vpu_hws_log_buffer_entry[] (vpu_timestamp, operation_type,
 *                                                  operation_data[2])
 *
 * operation_type values of interest:
 *   0  ctx_state_change
 *   1  queue_new_work    <-- FW dispatches job to tiles; boundary pre → tile
 *   2  queue_unwait_sync
 *   3  queue_no_more_work
 *   4  queue_wait_sync
 *
 * VPU invariant timer: PLL_PROFILING_FREQ_DEFAULT = 38 400 000 Hz (26 ns/tick).
 */

#include <linux/debugfs.h>
#include <linux/seq_file.h>

#include <uapi/drm/ivpu_accel.h>

#include "ivpu_drv.h"
#include "ivpu_fw.h"
#include "ivpu_gem.h"
#include "ivpu_ipc.h"
#include "ivpu_jsm_msg.h"
#include "ivpu_sched_log.h"
#include "vpu_boot_api.h"
#include "vpu_jsm_api.h"

/* Ring buffer capacity (entries).  4096 × 32 B = 128 KB of entries. */
#define IVPU_SCHED_LOG_ENTRIES		4096u

/* VPU invariant timer frequency (38.4 MHz, DVFS-independent). */
#define IVPU_VPU_TIMER_FREQ_HZ		38400000ULL

/*
 * Module-level storage removed: sched_log_bo and sched_log_dbgfs_done
 * are now fields of struct ivpu_device (per-device, not global).
 */

/* Human-readable names for vpu_hws_log_buffer_entry::operation_type */
static const char * const ivpu_sched_op_names[] = {
	"ctx_state_change",	/* 0 */
	"queue_new_work",	/* 1 – FW dispatches job to tiles */
	"queue_unwait_sync",	/* 2 */
	"queue_no_more_work",	/* 3 */
	"queue_wait_sync",	/* 4 */
};

static int ivpu_sched_log_show(struct seq_file *s, void *v)
{
	struct ivpu_device *vdev = s->private;
	struct vpu_hws_log_buffer_header *hdr;
	struct vpu_hws_log_buffer_entry  *entries;
	u32 first_free, wraparound, total, i;

	if (!vdev->sched_log_bo) {
		seq_puts(s, "# sched_log buffer not allocated (HWS mode not active or first boot not yet resumed?)\n");
		return 0;
	}

	hdr     = ivpu_bo_vaddr(vdev->sched_log_bo);
	entries = (struct vpu_hws_log_buffer_entry *)(hdr + 1);

	first_free  = READ_ONCE(hdr->first_free_entry_index);
	wraparound  = READ_ONCE(hdr->wraparound_count);
	total       = (u32)READ_ONCE(hdr->num_of_entries);
	total       = min(total, IVPU_SCHED_LOG_ENTRIES);

	seq_printf(s,
		   "# HWS scheduling log: capacity=%u  first_free=%u  wraparound=%u\n# seq  operation              vpu_ts_ticks    vpu_ts_us    op_data[0]           op_data[1]\n",
		   total, first_free, wraparound);

	if (total == 0) {
		seq_puts(s, "# (empty – FW has not written any entries yet)\n");
		return 0;
	}

	if (wraparound == 0) {
		/* Buffer has not yet wrapped: entries [0, first_free) are valid */
		u32 count = min(first_free, total);

		for (i = 0; i < count; i++) {
			struct vpu_hws_log_buffer_entry *e = &entries[i];
			u32 op   = READ_ONCE(e->operation_type);
			u64 ts   = READ_ONCE(e->vpu_timestamp);
			u64 us   = ts * 1000000ULL / IVPU_VPU_TIMER_FREQ_HZ;
			const char *name = (op < ARRAY_SIZE(ivpu_sched_op_names))
					   ? ivpu_sched_op_names[op] : "unknown";

			seq_printf(s, "  %-4u %-22s %15llu %12llu   %#-20llx %#llx\n",
				   i, name, ts, us,
				   READ_ONCE(e->operation_data[0]),
				   READ_ONCE(e->operation_data[1]));
		}
	} else {
		/* Buffer has wrapped: all entries valid, oldest is at first_free */
		for (i = 0; i < total; i++) {
			u32 idx  = (first_free + i) % total;
			struct vpu_hws_log_buffer_entry *e = &entries[idx];
			u32 op   = READ_ONCE(e->operation_type);
			u64 ts   = READ_ONCE(e->vpu_timestamp);
			u64 us   = ts * 1000000ULL / IVPU_VPU_TIMER_FREQ_HZ;
			const char *name = (op < ARRAY_SIZE(ivpu_sched_op_names))
					   ? ivpu_sched_op_names[op] : "unknown";

			seq_printf(s, "  %-4u %-22s %15llu %12llu   %#-20llx %#llx\n",
				   i, name, ts, us,
				   READ_ONCE(e->operation_data[0]),
				   READ_ONCE(e->operation_data[1]));
		}
	}

	return 0;
}

static int ivpu_sched_log_fops_open(struct inode *inode, struct file *file)
{
	return single_open(file, ivpu_sched_log_show, inode->i_private);
}

static const struct file_operations ivpu_sched_log_fops = {
	.owner   = THIS_MODULE,
	.open    = ivpu_sched_log_fops_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

/**
 * ivpu_sched_log_enable() - Allocate log buffer and register it with the FW.
 *
 * Safe to call on every resume; the GEM buffer is allocated only once and
 * re-used across suspend/resume cycles.  The ring-buffer header is zeroed on
 * each call so each active session starts with a clean log.
 *
 * Failures to send the JSM message are non-fatal (logged as warnings) so that
 * a scheduling-log error never aborts the boot sequence.
 */
int ivpu_sched_log_enable(struct ivpu_device *vdev)
{
	const size_t buf_size = sizeof(struct vpu_hws_log_buffer_header) +
				IVPU_SCHED_LOG_ENTRIES *
				sizeof(struct vpu_hws_log_buffer_entry);
	struct vpu_hws_log_buffer_header *hdr;
	int ret;

	/* Allocate the buffer exactly once; re-use it on subsequent resumes. */
	if (!vdev->sched_log_bo) {
		vdev->sched_log_bo = ivpu_bo_create_global(vdev,
							   PAGE_ALIGN(buf_size),
							   DRM_IVPU_BO_WC |
							   DRM_IVPU_BO_MAPPABLE);
		if (!vdev->sched_log_bo) {
			ivpu_warn(vdev,
				  "Failed to allocate HWS scheduling log buffer\n");
			return -ENOMEM;
		}
	}

	/* Register the debugfs entry once (debugfs root survives suspend). */
	if (!vdev->sched_log_dbgfs_done) {
		debugfs_create_file("sched_log", 0444,
				    vdev->drm.debugfs_root,
				    vdev, &ivpu_sched_log_fops);
		vdev->sched_log_dbgfs_done = true;
	}

	/*
	 * Zero the entire buffer on each boot so readers never see stale data
	 * from the previous session.  Also resets first_free_entry_index and
	 * wraparound_count to 0.
	 */
	hdr = ivpu_bo_vaddr(vdev->sched_log_bo);
	memset(hdr, 0, PAGE_ALIGN(buf_size));
	hdr->num_of_entries = IVPU_SCHED_LOG_ENTRIES;

	/*
	 * Tell the FW about the buffer.  Use ivpu_ipc_send_receive_internal
	 * (no ivpu_rpm_get) because this function is called from ivpu_resume()
	 * which runs inside the runtime-PM resume callback.  Calling
	 * ivpu_rpm_get from within that callback causes a recursive resume
	 * attempt that always fails.
	 *
	 * engine_idx=0 (VPU_ENGINE_COMPUTE), host_ssid=0 (global / all contexts).
	 */
	{
		struct vpu_jsm_msg req = {
			.type = cpu_to_le32(VPU_JSM_MSG_HWS_SET_SCHEDULING_LOG),
		};
		struct vpu_jsm_msg resp;

		req.payload.hws_set_scheduling_log.engine_idx    = VPU_ENGINE_COMPUTE;
		req.payload.hws_set_scheduling_log.host_ssid     = 0;
		req.payload.hws_set_scheduling_log.vpu_log_buffer_va =
			cpu_to_le64(vdev->sched_log_bo->vpu_addr);
		req.payload.hws_set_scheduling_log.notify_index  = 0;

		ret = ivpu_ipc_send_receive_internal(vdev, &req,
						     VPU_JSM_MSG_HWS_SET_SCHEDULING_LOG_RSP,
						     &resp, VPU_IPC_CHAN_ASYNC_CMD,
						     vdev->timeout.jsm);
		if (ret)
			ivpu_warn(vdev,
				  "Failed to enable HWS scheduling log: %d\n", ret);
	}

	/* Non-fatal: return 0 so a logging failure never aborts boot. */
	return 0;
}

/**
 * ivpu_sched_log_disable() - Free the log buffer on device removal.
 *
 * Must be called before ivpu_mmu_global_context_fini() because the BO is
 * mapped in the global MMU context.
 */
void ivpu_sched_log_disable(struct ivpu_device *vdev)
{
	if (!vdev->sched_log_bo)
		return;

	ivpu_bo_free(vdev->sched_log_bo);
	vdev->sched_log_bo = NULL;
	vdev->sched_log_dbgfs_done = false;
}
