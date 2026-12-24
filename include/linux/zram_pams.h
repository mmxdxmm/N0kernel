/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_ZRAM_PAMS_H
#define _LINUX_ZRAM_PAMS_H

#include <linux/types.h>

struct task_struct;

/*
 * Process-Aware Memory Storage (PAMS) public hooks and zram bridge API.
 *
 * Locking / context invariants:
 *  - pams_ttwu_hook / pams_binder_hook run in arbitrary caller context
 *    (including IRQ-off or spinlock-held). They never sleep, never allocate,
 *    never take mutex/rwsem, never call wake_up_process() or ttwu. They only
 *    update atomic counters and push to static lockless ring buffers, then
 *    queue a static irq_work item.
 *  - All zram bridge functions run in process context only and are defined in
 *    drivers/block/zram/zram_drv.c when CONFIG_ZRAM=y. When CONFIG_ZRAM=n or m,
 *    __weak stubs in mm/zram_pams.c safely degrade zram-specific features.
 *    (When CONFIG_ZRAM=y both vmlinux objects are builtin, and the strong
 *    definition in zram_drv.o overrides the __weak definition.)
 */

void pams_ttwu_hook(struct task_struct *p);
void pams_binder_hook(struct task_struct *target_tsk);

/* S0 probing (process context only). */
unsigned long pams_zram_get_swap_mem_used_bytes(void);
void pams_zram_refresh_caps(bool *active_is_zram, bool *active_has_backing,
			    u64 *bd_writes, unsigned long *used_bytes);

/* S5 IDLE marking for a single zram swap type (process context only). */
int pams_zram_mark_entries_idle(unsigned int type, unsigned long *offsets,
				unsigned int nr, unsigned int *marked);

/*
 * S5/F13 targeted writeback of IDLE non-WB slots of `type` at `offsets`
 * into clustered contiguous backing blocks (process context only).
 */
int pams_zram_writeback_entries(unsigned int type, const unsigned long *offsets,
				unsigned int nr, unsigned long *written_out);

/* F19 backing storage congestion check (process context only). */
bool pams_zram_backing_storage_busy(void);

#endif /* _LINUX_ZRAM_PAMS_H */