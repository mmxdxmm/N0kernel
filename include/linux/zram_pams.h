/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_ZRAM_PAMS_H
#define _LINUX_ZRAM_PAMS_H

#include <linux/types.h>

struct task_struct;
struct swap_info_struct;
struct zram;

/*
 * Process-Aware Memory Storage (PAMS) public hooks and zram bridge API.
 *
 * Locking / context invariants:
 *  - pams_ttwu_hook / pams_binder_hook run in arbitrary caller context
 *    (including IRQ-off or spinlock-held). They never sleep, never allocate,
 *    never take mutex/rwsem, never call wake_up_process() or ttwu. They only
 *    update atomic counters and push to static lockless ring buffers, then
 *    queue a static irq_work item.
 *  - pams_zram_wb_slot_keep_base() runs in softirq context (swap bio
 *    completion). It never sleeps, never allocates and never takes a
 *    mutex/rwsem; only a non-blocking per-slot bit lock is attempted.
 *  - All other zram bridge functions run in process context only and are
 *    defined in drivers/block/zram/zram_drv.c when CONFIG_ZRAM=y. When
 *    CONFIG_ZRAM=n or m, __weak stubs in mm/zram_pams.c safely degrade
 *    zram-specific features.
 */

void pams_ttwu_hook(struct task_struct *p);
void pams_binder_hook(struct task_struct *target_tsk);

/* S0 probing (process context only). */
unsigned long pams_zram_get_swap_mem_used_bytes(void);
void pams_zram_refresh_caps(bool *active_is_zram, bool *active_has_backing,
			    u64 *bd_writes, unsigned long *used_bytes);

/*
 * S5 IDLE marking for a single zram swap type (process context only).
 * Only slots that transition from non-IDLE to IDLE in this call are counted
 * in *marked and compacted into offsets[0 .. *marked-1]; slots that were
 * already IDLE are left untouched and not double-counted. This keeps the
 * marked_idle_pages statistic truthful and avoids re-marking storms.
 */
int pams_zram_mark_entries_idle(unsigned int type, unsigned long *offsets,
				unsigned int nr, unsigned int *marked);

/*
 * Targeted batch writeback of IDLE non-WB slots of `type` at `offsets`
 * using the merged-bio engine (process context only).
 */
int pams_zram_writeback_entries(unsigned int type, const unsigned long *offsets,
				unsigned int nr, unsigned long *written_out,
				bool *stopped_by_limit);

/* F19 backing storage congestion check (process context only). */
bool pams_zram_backing_storage_busy(void);

/*
 * Repair A / softirq-safe probe: true when slot `offset` of swap device `sis`
 * is currently a ZRAM_WB page that is neither ZRAM_SAME, nor in-flight
 * (ZRAM_PP_SLOT), nor pending async-GC reclaim (gc_map). In that case
 * mm/page_io.c keeps the swap cache page clean and leaves the flash copy
 * allocated instead of freeing it and re-dirtying the page.
 */
bool pams_zram_wb_slot_keep_base(struct swap_info_struct *sis,
				 unsigned long offset);

/*
 * Manual bulk writeback (process context only).
 *   mode 0: write back only slots already marked ZRAM_IDLE
 *   mode 1: mark every eligible slot ZRAM_IDLE first, then write all of them
 * `max_pages` limits how many slots this call will submit (0 = no limit).
 * `stopped_by_limit` is set when the call stopped because the zram
 * writeback quota reserve (32 pages) was reached.
 */
int pams_zram_bulk_writeback(unsigned int mode, unsigned long max_pages,
			     unsigned long *written_out, bool *stopped_by_limit);

/*
 * writeback_store() takeover hook (v7.2):
 *   0         -> not taken over, native writeback_store path runs
 *   >0        -> handled successfully (caller returns len)
 *   negative  -> handled with error (-EAGAIN / -ENODEV / -EIO / -ENOSPC / ...),
 *                propagated to the sysfs writer unchanged.
 * wb_mode uses native IDLE_WRITEBACK / HUGE_WRITEBACK / INCOMPRESSIBLE_WRITEBACK
 * bit flags. PAGE_WRITEBACK (page_index=N) is never taken over.
 */
int pams_zram_writeback_store_hook(struct zram *zram, int wb_mode);

/* Swap type index of the active zram-backed swap device, or -1. */
int pams_zram_active_swap_type(void);

/*
 * Runtime switch query used by the zram bridge (repair A): true when PAMS is
 * enabled and keep_wb_clean_base is on. Implemented in mm/zram_pams.c.
 */
bool pams_keep_wb_clean_base(void);

/* Runtime switch query used by the zram writeback_store takeover hook. */
bool pams_writeback_hook_enabled(void);

/* Runtime batch size (pages) for the merged-bio writeback path. */
unsigned int pams_wb_batch_pages(void);

/*
 * Statistics hook for the zram bridge writeback path (defined in
 * mm/zram_pams.c). `pages` committed pages in `batches` merged bios; when
 * `limit_stop` is non-zero the caller stopped to protect the writeback quota.
 */
void pams_wb_account(unsigned long pages, unsigned long batches,
		     unsigned long limit_stop);

/* Statistics hook for the writeback_store takeover hook itself. */
void pams_wb_hook_stats(unsigned long calls, unsigned long pages);

#endif /* _LINUX_ZRAM_PAMS_H */