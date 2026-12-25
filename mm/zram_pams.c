// SPDX-License-Identifier: GPL-2.0
/*
 * N0kernel PAMS - Process-Aware Memory Storage (cold migration & async prefetch)
 *
 * Target: N0kernel staging (Linux 4.19.246, arm64, MGLRU/LRU compatible).
 * Design constraints:
 *  - Kconfig depends only on SWAP. zram / writeback / MEMCG / THP are runtime
 *    probed or #ifdef/IS_ENABLED guarded. Never touches zram->disksize,
 *    backing_dev binding or swapon/swapoff (ownership stays with userspace).
 *  - All shared-file hooks run in any context (including IRQ-off / spinlock
 *    held) and only do lockless atomic ops + static ring push + irq_work_queue.
 *  - Active pageout (S4) reuses native reclaim_pages()/shrink_page_list() just
 *    like MADV_PAGEOUT, so add_to_swap / try_to_unmap / swap_writepage / memcg
 *    handling are 100% kernel-native on both classic LRU and MGLRU.
 *  - Prefetch (F series) reads into native swap cache via read_swap_cache_async
 *    (which puts pages on LRU and handles refault tracking); do_swap_page()
 *    later maps and charges them to the target process's own mm/memcg with
 *    zero custom page->mem_cgroup manipulation.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/mm_types.h>
#include <linux/page-flags.h>
#include <linux/page_idle.h>
#include <linux/pagemap.h>
#include <linux/pagewalk.h>
#include <linux/rmap.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/swapfile.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/cputime.h>
#include <linux/sched/task.h>
#include <linux/cgroup.h>
#include <linux/freezer.h>
#include <linux/kthread.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/irq_work.h>
#include <linux/sysfs.h>
#include <linux/kobject.h>
#include <linux/blkdev.h>
#include <linux/writeback.h>
#include <linux/cgroup.h>
#include <linux/ioprio.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/sort.h>
#include <linux/hash.h>
#include <linux/uaccess.h>
#include <uapi/linux/oom.h>
#include <asm/tlb.h>
#include <linux/zram_pams.h>

#include "internal.h"

#ifndef OOM_SCORE_ADJ_DEFAULT
#define OOM_SCORE_ADJ_DEFAULT 0
#endif

/* Tracking table geometry (preallocated, bounded). */
#define PAMS_PROC_HT_BITS	8
#define PAMS_PROC_HT_SIZE	(1U << PAMS_PROC_HT_BITS)
#define PAMS_MAX_TRACKED	512
#define PAMS_HT_MASK		(PAMS_PROC_HT_SIZE - 1U)

/* Lockless wakeup-hint table indexed by hash(tgid). */
#define PAMS_HINT_BITS		9
#define PAMS_HINT_SIZE		(1U << PAMS_HINT_BITS)
#define PAMS_HINT_MASK		(PAMS_HINT_SIZE - 1U)

/* Lockless request rings. Single consumer kthread per ring. */
#define PAMS_S_RING_SIZE	128U
#define PAMS_S_RING_MASK	(PAMS_S_RING_SIZE - 1U)
#define PAMS_PF_RING_SIZE	128U
#define PAMS_PF_RING_MASK	(PAMS_PF_RING_SIZE - 1U)

/* S job bitmask. */
#define PAMS_SJOB_S3		BIT(0)
#define PAMS_SJOB_S4		BIT(1)
#define PAMS_SJOB_S5		BIT(2)
#define PAMS_SJOB_ALL		(PAMS_SJOB_S3 | PAMS_SJOB_S4 | PAMS_SJOB_S5)

/* Prefetch batch size: 16 pages = 64KB sequential IO slice (F15). */
#define PAMS_PF_BATCH		16U
#define PAMS_PF_CANDS_MAX	128U

/* S5 batch size (<= 32 keeps stack frame small). */
#define PAMS_S5_BATCH		32U

/* Coldness grades (S2). */
#define PAMS_GRADE_HOT		0U
#define PAMS_GRADE_WARM		1U
#define PAMS_GRADE_COLD		2U
#define PAMS_GRADE_FRIGID	3U

/* S0 modes (match table ordering in pams_mode_tbl). */
enum pams_mode {
	PAMS_MODE_NONE = 0,
	PAMS_MODE_ZRAM_ONLY = 1,
	PAMS_MODE_LEGACY_SWAP = 2,
	PAMS_MODE_FULL = 3,
};

#define PAMS_CAP_SWAP		BIT(0)
#define PAMS_CAP_ZRAM		BIT(1)
#define PAMS_CAP_BACKING	BIT(2)
#define PAMS_CAP_BD_WRITES	BIT(3)

/* Runtime tunables (all atomic so sysfs writes need no locks). */
struct pams_tunables {
	atomic_t enabled;
	atomic_t prefetch_enabled;
	atomic_t zram_only_prefetch;
	atomic_t binder_prefetch_enabled;
	atomic_t sample_period_ms;
	atomic_t cpu_low_pct;
	atomic_t pf_low_per_sec;
	atomic_t cold_min_ms;
	atomic_t frigid_ms;
	atomic_t rss_min_mb;
	atomic_t batch_pages;
	atomic_t swapout_proc_budget;
	atomic_t swapout_global_budget;
	atomic_t wb_global_budget;
	atomic_t zram_mem_max_pct;
	atomic_t mem_low_watermark_pct;
	atomic_t cold_rss_high_mb;
	atomic_t min_oom_score_adj;
	atomic_t pf_trigger_interval_ms;
	atomic_t pf_scan_budget;
	atomic_t pf_pages_per_proc;
	atomic_t pf_pressure_swap_pct;
	atomic_t pf_min_avail_mem_pct;
	atomic_t pf_low_prio;
	atomic_t wake_holdoff_ms;
	atomic_t ext_wb_active_pages;
	atomic_t pf_zram_ram_prefetch;
	atomic_t boot_grace_ms;	/* early boot IO holdoff in ms */
	atomic_t swap_frozen_enabled;	/* default 0: do not S4-swap cgroup-frozen apps */
	atomic_t keep_wb_clean_base;	/* repair A: keep clean ZRAM_WB flash base */
	atomic_t target_avail_mb;	/* S4 water-mark driven gate (MemAvailable) */
	atomic_t auto_writeback_enable;	/* 1 = auto writeback cooled IDLE pages when enabled */
	atomic_t wb_batch_pages;	/* merged bio writeback batch (pages) */
	atomic_t require_idle;		/* auto writeback only for IDLE slots */
	atomic_t writeback_hook_enable;	/* 1 = take over zram writeback_store bulk commands */
	atomic_t auto_wb_cool_ms;	/* cooldown before auto writeback of IDLE slots */
	atomic_t pf_bg_wake_enable;	/* 1 = allow ttwu(prefetch) for background */
	atomic_t pf_cluster_read_enable;	/* wider plug batch for sorted reads */
};

static struct pams_tunables pams_cfg = {
	.enabled = ATOMIC_INIT(1),
	.prefetch_enabled = ATOMIC_INIT(1),
	.zram_only_prefetch = ATOMIC_INIT(0),	/* zram RAM-resident IO is pointless by default */
	.binder_prefetch_enabled = ATOMIC_INIT(1),
	.sample_period_ms = ATOMIC_INIT(2000),
	.cpu_low_pct = ATOMIC_INIT(1),
	.pf_low_per_sec = ATOMIC_INIT(10),
	.cold_min_ms = ATOMIC_INIT(30000),
	.frigid_ms = ATOMIC_INIT(300000),
	.rss_min_mb = ATOMIC_INIT(50),
	.batch_pages = ATOMIC_INIT(256),
	.swapout_proc_budget = ATOMIC_INIT(1024),
	.swapout_global_budget = ATOMIC_INIT(4096),
	.wb_global_budget = ATOMIC_INIT(1024),
	.zram_mem_max_pct = ATOMIC_INIT(25),
	.mem_low_watermark_pct = ATOMIC_INIT(10),
	.cold_rss_high_mb = ATOMIC_INIT(512),
	.min_oom_score_adj = ATOMIC_INIT(101),
	.pf_trigger_interval_ms = ATOMIC_INIT(2000),
	.pf_scan_budget = ATOMIC_INIT(16384),
	.pf_pages_per_proc = ATOMIC_INIT(32),
	.pf_pressure_swap_pct = ATOMIC_INIT(10),
	.pf_min_avail_mem_pct = ATOMIC_INIT(0),
	.pf_low_prio = ATOMIC_INIT(1),
	.wake_holdoff_ms = ATOMIC_INIT(10000),
	.ext_wb_active_pages = ATOMIC_INIT(16),
	.pf_zram_ram_prefetch = ATOMIC_INIT(0),
	.boot_grace_ms = ATOMIC_INIT(90000),
	.swap_frozen_enabled = ATOMIC_INIT(1),
	.keep_wb_clean_base = ATOMIC_INIT(1),
	.target_avail_mb = ATOMIC_INIT(1536),
	.auto_writeback_enable = ATOMIC_INIT(1),
	.wb_batch_pages = ATOMIC_INIT(16),
	.require_idle = ATOMIC_INIT(1),
	.writeback_hook_enable = ATOMIC_INIT(1),
	.auto_wb_cool_ms = ATOMIC_INIT(60000),
	.pf_bg_wake_enable = ATOMIC_INIT(1),
	.pf_cluster_read_enable = ATOMIC_INIT(0),
};

struct pams_stats {
	atomic_long_t samples;
	atomic_long_t demoted_pages;
	atomic_long_t swapped_out_pages;
	atomic_long_t marked_idle_pages;
	atomic_long_t written_back_pages;
	atomic_long_t s8_rejected;
	atomic_long_t s4_capacity_fail;
	atomic_long_t s7_gate_skip;
	atomic_long_t zram_over_limit_events;
	atomic_long_t mode_changes;
	atomic_long_t frozen_bypass;
	atomic_long_t wakeups_seen;
	atomic_long_t binder_triggers;
	atomic_long_t pf_triggered;
	atomic_long_t pf_ratelimited;
	atomic_long_t pf_submitted;
	atomic_long_t pf_scanned_pages;
	atomic_long_t pf_pages_ok;
	atomic_long_t pf_failed;
	atomic_long_t pf_batch_runs;
	atomic_long_t pf_legacy_cluster_pages;
	atomic_long_t s6_holdoff_skips;
	atomic_long_t pf_f5_skipped;
	atomic_long_t pf_f6_skipped;
	atomic_long_t pf_vma_fallback_ok;
	atomic_long_t zram_relief_success;
	atomic_long_t zram_relief_fail;
	atomic_long_t s4_kept_ref_pages;
	atomic_long_t pf_f5_fast_drop;
	/* v7 counters */
	atomic_long_t wb_batched_pages;		/* pages written by merged bio */
	atomic_long_t wb_batches;		/* merged bio submissions */
	atomic_long_t wb_limit_guard_stops;	/* stopped to protect wb limit */
	atomic_long_t force_wb_calls;		/* manual bulk writeback calls */
	atomic_long_t s4_watermark_skip;	/* S4 skipped: above target watermark */
	atomic_long_t s4_cold_time_skip;	/* S4 pages kept: not cold long enough */
	atomic_long_t s4_cursor_moved;		/* scan cursors advanced fully */
	atomic_long_t s5_idle_only_skips;	/* auto wb refused non-IDLE slot */
	atomic_long_t pf_bg_wake_skipped;	/* bg wake filter dropped a job */
	atomic_long_t pf_job_misc_skipped;	/* job dropped: no task/mm/etc */
	/* v7.2 counters */
	atomic_long_t wb_hook_calls;		/* external writeback_store requests taken over */
	atomic_long_t wb_hook_pages;		/* pages written via writeback_store hook */
	atomic_long_t auto_wb_pages;		/* pages written by PAMS active auto writeback */
	atomic_long_t s5_skipped_no_backing;	/* S5 skipped: no zram/backing or auto wb off */
	atomic_long_t s4_backoff_skips;		/* S4 skipped due to capacity backoff */
};

static struct pams_stats pams_st;
#define PAMS_INC(f)		atomic_long_inc(&pams_st.f)
#define PAMS_ADD(f, n)		atomic_long_add((long)(n), &pams_st.f)
#define PAMS_READ(f)		atomic_long_read(&pams_st.f)

static atomic_t pams_mode_snap = ATOMIC_INIT(PAMS_MODE_NONE);
static atomic_t pams_caps_snap = ATOMIC_INIT(0);
static atomic_long_t pams_s4_global_budget = ATOMIC_LONG_INIT(4096);
static atomic_long_t pams_s5_global_budget = ATOMIC_LONG_INIT(1024);
static unsigned long pams_fg_active_until;	/* jiffies; written/read by kthreads */
static atomic_long_t pams_s4_backoff_until_ms = ATOMIC_LONG_INIT(0);

/*
 * Auto-writeback cooldown FIFO (process context, pams-sd only).
 * Each entry is (swap_offset, mark_ms): a slot newly marked IDLE is pushed
 * here and becomes eligible for auto writeback only after auto_wb_cool_ms
 * has elapsed. zram_accessed() clears ZRAM_IDLE on any access, so when we
 * pop an entry after the cooldown we re-verify ZRAM_IDLE at writeback time
 * (inside pams_zram_writeback_entries, which requires IDLE). This works even
 * without CONFIG_ZRAM_MEMORY_TRACKING and uses fixed, bounded memory.
 */
#define PAMS_COOL_Q_SIZE	8192U
#define PAMS_COOL_Q_MASK	(PAMS_COOL_Q_SIZE - 1U)
struct pams_cool_ent {
	unsigned long offset;
	u64 mark_ms;
};
static struct pams_cool_ent pams_cool_q[PAMS_COOL_Q_SIZE];
static unsigned int pams_cool_q_head;
static unsigned int pams_cool_q_tail;	/* head == tail => empty */

/* =========================================================================
 * C1 lookup tables
 * ========================================================================= */

/* [swap_present][is_zram][has_backing] -> mode */
static const u8 pams_mode_tbl[2][2][2] = {
	{ { PAMS_MODE_NONE, PAMS_MODE_NONE }, { PAMS_MODE_NONE, PAMS_MODE_NONE } },
	{ { PAMS_MODE_LEGACY_SWAP, PAMS_MODE_LEGACY_SWAP },
	  { PAMS_MODE_ZRAM_ONLY, PAMS_MODE_FULL } },
};

/*
 * S8 boundary table. Index bits: bit0=kthread/no-mm/exiting/no-sighand,
 * bit1=adj < min_oom_score_adj (foreground or system-critical), bit2=frozen.
 * Value bits: bit0=S4/S5 swapout allowed, bit1=F prefetch allowed.
 */
static const u8 pams_s8_tbl[8] = {
	0x03,	/* 0: background non-frozen -> S4/S5 allowed (bit0) + F prefetch allowed (bit1) */
	0x00,	/* 1: exiting / no mm / kthread -> forbidden */
	0x00,	/* 2: foreground / critical (adj < threshold) -> forbidden */
	0x00,	/* 3: foreground + exiting -> forbidden */
	0x01,	/* 4: frozen background -> S4/S5 allowed (ideal cold target), F off while frozen */
	0x00,	/* 5: frozen + exiting -> forbidden */
	0x00,	/* 6: frozen foreground -> forbidden */
	0x00,	/* 7: forbidden */
};

/* S3 mode branch: bit0=demote anon, bit1=demote file. */
static const u8 pams_s3_mode_tbl[4] = {
	0x2,	/* NONE: demote file pages */
	0x1,	/* ZRAM_ONLY: demote anon */
	0x1,	/* LEGACY_SWAP: demote anon */
	0x1,	/* FULL: demote anon */
};

/* S4/S5 mode enable: bit0=S4, bit1=S5. */
static const u8 pams_s45_tbl[4] = { 0x0, 0x1, 0x1, 0x3 };

/* F mode enable table:
 * bit0 (0x01) = F1~F12 base prefetch enabled in this mode
 * bit1 (0x02) = F13~F15 clustered writeback/batch hint path enabled (FULL only)
 * bit2 (0x04) = full prefetch budget (1 = full budget, 0 = half budget) */
static const u8 __maybe_unused pams_f_tbl[4] = {
	0x00,	/* NONE: disabled (bit0=0) */
	0x01,	/* ZRAM_ONLY: F enabled, no zram cluster path, half budget (bit2=0) */
	0x05,	/* LEGACY_SWAP: F enabled, no zram cluster, full budget */
	0x07,	/* FULL: F enabled, F13~F15 cluster enabled, full budget */
};

/* F6 pressure source selector: bit0=check swap free, bit1=check zram mem cap,
 * bit2=hard-disable. */
static const u8 __maybe_unused pams_f6_src_tbl[4] = {
	0x04,	/* NONE */
	0x02,	/* ZRAM_ONLY: zram mem_used_total */
	0x01,	/* LEGACY_SWAP: nr_swap_pages */
	0x03,	/* FULL: both */
};

/* F12 VMA classification: [anon][bad_vma_flags] -> index table value */
static const u8 __maybe_unused pams_f12_vma_tbl[4] = {
	1,	/* 0: anonymous, clean flags -> scan */
	0,	/* 1: anonymous, special flags -> skip */
	0,	/* 2: file/shared, clean -> skip (only anon swap pages wanted) */
	0,	/* 3: file/shared, special -> skip */
};

/* F12 PTE classification:
 * index bit0 = is present PTE, bit1 = is pte_none, bit2 = non_swap_entry
 * Only non-present, non-none, real swap entry hits table index 0. */
static const u8 __maybe_unused pams_f12_pte_tbl[8] = {
	1,	/* 0: !present && !none && !non_swap_entry -> real swap entry */
	0,	/* 1 */
	0,	/* 2: none */
	0,	/* 3 */
	0,	/* 4: present */
	0,	/* 5 */
	0,	/* 6 */
	0,	/* 7: non_swap_entry (migration, device private, hwpoison, etc.) */
};


/* =========================================================================
 * Weak fallbacks for zram bridge (strong definitions in zram_drv.c).
 * ========================================================================= */
unsigned long __weak pams_zram_get_swap_mem_used_bytes(void)
{
	return 0;
}

void __weak pams_zram_refresh_caps(bool *active_is_zram, bool *active_has_backing,
				   u64 *bd_writes, unsigned long *used_bytes)
{
	if (active_is_zram)
		*active_is_zram = false;
	if (active_has_backing)
		*active_has_backing = false;
	if (bd_writes)
		*bd_writes = 0;
	if (used_bytes)
		*used_bytes = 0;
}

int __weak pams_zram_mark_entries_idle(unsigned int type,
				       unsigned long *offsets,
				       unsigned int nr, unsigned int *marked)
{
	(void)type;
	(void)offsets;
	(void)nr;
	if (marked)
		*marked = 0;
	return -EOPNOTSUPP;
}

int __weak pams_zram_writeback_entries(unsigned int type,
				       const unsigned long *offsets,
				       unsigned int nr, unsigned long *written_out,
				       bool *stopped_by_limit)
{
	(void)type;
	(void)offsets;
	(void)nr;
	if (written_out)
		*written_out = 0;
	if (stopped_by_limit)
		*stopped_by_limit = false;
	return -EOPNOTSUPP;
}

bool __weak pams_zram_backing_storage_busy(void)
{
	return false;
}

/* Weak fallback for the repair-A probe: when zram is built as a module or
 * not at all, nothing can be a ZRAM_WB slot. */
bool __weak pams_zram_wb_slot_keep_base(struct swap_info_struct *sis,
					unsigned long offset)
{
	(void)sis;
	(void)offset;
	return false;
}

int __weak pams_zram_bulk_writeback(unsigned int mode, unsigned long max_pages,
				    unsigned long *written_out,
				    bool *stopped_by_limit)
{
	(void)mode;
	(void)max_pages;
	if (written_out)
		*written_out = 0;
	if (stopped_by_limit)
		*stopped_by_limit = false;
	return -EOPNOTSUPP;
}

int __weak pams_zram_active_swap_type(void)
{
	return -1;
}

int __weak pams_zram_writeback_store_hook(struct zram *zram, int wb_mode)
{
	(void)zram;
	(void)wb_mode;
	return 0;
}

/* Runtime switch queried by the zram bridge (repair A). */
bool pams_keep_wb_clean_base(void)
{
	return atomic_read(&pams_cfg.enabled) &&
	       atomic_read(&pams_cfg.keep_wb_clean_base);
}
EXPORT_SYMBOL_GPL(pams_keep_wb_clean_base);

bool pams_writeback_hook_enabled(void)
{
	return atomic_read(&pams_cfg.enabled) &&
	       atomic_read(&pams_cfg.writeback_hook_enable);
}
EXPORT_SYMBOL_GPL(pams_writeback_hook_enabled);

/* Runtime batch size for the merged-bio writeback path. */
unsigned int pams_wb_batch_pages(void)
{
	return (unsigned int)atomic_read(&pams_cfg.wb_batch_pages);
}
EXPORT_SYMBOL_GPL(pams_wb_batch_pages);

/* Statistics hook called by the zram bridge after a batch completes. */
void pams_wb_account(unsigned long pages, unsigned long batches,
		     unsigned long limit_stop)
{
	if (pages)
		PAMS_ADD(wb_batched_pages, pages);
	if (batches)
		PAMS_ADD(wb_batches, batches);
	if (limit_stop)
		PAMS_ADD(wb_limit_guard_stops, limit_stop);
}
EXPORT_SYMBOL_GPL(pams_wb_account);

void pams_wb_hook_stats(unsigned long calls, unsigned long pages)
{
	if (calls)
		PAMS_ADD(wb_hook_calls, calls);
	if (pages)
		PAMS_ADD(wb_hook_pages, pages);
}
EXPORT_SYMBOL_GPL(pams_wb_hook_stats);

/* =========================================================================
 * Per-process tracking records (hash table keyed by mm_struct pointer value,
 * which is never dereferenced for lifetime - mm lifetime is pinned via a
 * task reference under task_lock() every time it is used).
 * ========================================================================= */
struct pams_proc {
	struct hlist_node node;
	struct rcu_head rcu;
	refcount_t refs;
	unsigned long mm_key;
	u32 tgid;

	u64 last_cpu_ns;
	u64 last_faults;
	u64 last_sample_ms;
	u64 last_wake_ms;	/* last exact ttwu timestamp for this process */
	u64 last_cpu_active_ms;	/* last sample where process used non-trivial CPU */
	bool have_sample;

	u32 grade;
	u64 cold_since_ms;
	u32 s8_bits;
	unsigned long rss_pages;
	unsigned long s3_cursor;
	unsigned long s4_cursor;
	unsigned long s5_cursor;
	unsigned long pf_cursor;
	atomic_t s_work_queued;	/* PAMS_SJOB_* bits currently in S ring */
	atomic_t pf_queued;	/* bool: already queued in PF ring (dedup) */

	/*
	 * Per-chunk coldness timestamps (fix for "single-scan fake coldness").
	 *
	 * The address space is divided into 1MB chunk groups (256 pages).
	 * For each chunk we remember the boot time (ms) at which we last saw
	 * an accessed (young) page inside it, or the moment we started the
	 * cold clock. A chunk may only be handed to S4 once its cold clock
	 * has been running for at least cold_min_ms, which requires at least
	 * two full scan rounds with no young page observed in between.
	 * A page can therefore never be treated as cold in the same round
	 * its young bit was cleared.
	 *
	 * Storage is a fixed, bounded compact array (PAMS_CHUNK_SLOTS * 8B
	 * per tracked process, allocated lazily with the record).
	 */
#define PAMS_CHUNK_SHIFT	20U	/* 1MB chunk group */
#define PAMS_CHUNK_SLOTS	1024U	/* hashed: 8KB per tracked process */
#define PAMS_CHUNK_MASK		(PAMS_CHUNK_SLOTS - 1U)
/*
	 * Each slot packs (chunk_tag << 40) | stamp_ms so a distant chunk that
	 * hashes to the same slot can never inherit another chunk's cold clock.
	 */
	atomic64_t *chunk_cold;		/* 0 = never seen / not cold yet */
};

static DEFINE_SPINLOCK(pams_proc_lock);
static struct hlist_head pams_proc_ht[PAMS_PROC_HT_SIZE];
static unsigned int pams_proc_ht_count;
static struct pams_proc **pams_walk_buf;	/* preallocated at init */
#define PAMS_MAX_SCAN_TASKS	1024U
static struct task_struct **pams_scan_tasks;	/* preallocated task-ref array */
static DEFINE_MUTEX(pams_walk_mutex);

static unsigned long pams_total_cold_rss_pages;
static unsigned long pams_cold_count;
static unsigned long pams_grade_counts[4];

static struct task_struct *pams_sample_kthread;
static struct task_struct *pams_s_kthread;
#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
static struct task_struct *pams_pf_kthread;
#endif
static atomic_t pams_stopping = ATOMIC_INIT(0);
static atomic_t pams_init_done = ATOMIC_INIT(0);

static inline u64 pams_now_ms(void)
{
	return ktime_get_coarse_boottime_ns() / NSEC_PER_MSEC;
}

/* True only during early boot grace window (pure time check, no locks). */
static bool pams_in_boot_grace(u64 now_ms)
{
	unsigned int grace_ms = (unsigned int)atomic_read(&pams_cfg.boot_grace_ms);

	return grace_ms > 0 && now_ms < (u64)grace_ms;
}


static void pams_proc_put(struct pams_proc *pp)
{
	if (refcount_dec_and_test(&pp->refs)) {
		/*
		 * chunk_cold is a separate allocation: free it before handing the
		 * record to RCU. Safe because no RCU reader ever dereferences
		 * chunk_cold (only the owning kthreads and the sampler do, and
		 * they hold a refcount).
		 */
		kfree(pp->chunk_cold);
		pp->chunk_cold = NULL;
		kfree_rcu(pp, rcu);
	}
}

static struct pams_proc *pams_lookup_proc_mm_ref(unsigned long mm_key)
{
	struct pams_proc *pp = NULL;
	struct hlist_head *head;

	if (!mm_key)
		return NULL;
	head = &pams_proc_ht[hash_long(mm_key, PAMS_PROC_HT_BITS) & PAMS_HT_MASK];
	rcu_read_lock();
	hlist_for_each_entry_rcu(pp, head, node) {
		if (READ_ONCE(pp->mm_key) != mm_key)
			continue;
		if (refcount_inc_not_zero(&pp->refs)) {
			rcu_read_unlock();
			return pp;
		}
		/* refs==0 node: keep iterating without clobbering `pp` iterator. */
	}
	rcu_read_unlock();
	return NULL;
}

static struct pams_proc *pams_find_or_create_proc(unsigned long mm_key, u32 tgid)
{
	struct pams_proc *pp, *new_pp = NULL;
	unsigned long flags;
	u32 bucket;

	if (!mm_key || !tgid)
		return NULL;
	bucket = hash_long(mm_key, PAMS_PROC_HT_BITS) & PAMS_HT_MASK;

	spin_lock_irqsave(&pams_proc_lock, flags);
	hlist_for_each_entry(pp, &pams_proc_ht[bucket], node) {
		if (pp->mm_key == mm_key) {
			WRITE_ONCE(pp->tgid, tgid);
			refcount_inc(&pp->refs);
			spin_unlock_irqrestore(&pams_proc_lock, flags);
			return pp;
		}
	}
	spin_unlock_irqrestore(&pams_proc_lock, flags);

	if (READ_ONCE(pams_proc_ht_count) >= PAMS_MAX_TRACKED)
		return NULL;

	new_pp = kzalloc(sizeof(*new_pp), GFP_KERNEL);
	if (!new_pp)
		return NULL;
	INIT_HLIST_NODE(&new_pp->node);
	refcount_set(&new_pp->refs, 2);	/* table + caller */
	new_pp->mm_key = mm_key;
	new_pp->tgid = tgid;
	new_pp->grade = PAMS_GRADE_HOT;
	atomic_set(&new_pp->s_work_queued, 0);
	atomic_set(&new_pp->pf_queued, 0);
	new_pp->chunk_cold = kcalloc(PAMS_CHUNK_SLOTS, sizeof(atomic64_t),
				     GFP_KERNEL);
	if (!new_pp->chunk_cold) {
		kfree(new_pp);
		return NULL;
	}

	spin_lock_irqsave(&pams_proc_lock, flags);
	hlist_for_each_entry(pp, &pams_proc_ht[bucket], node) {
		if (pp->mm_key == mm_key) {
			WRITE_ONCE(pp->tgid, tgid);
			refcount_inc(&pp->refs);
			spin_unlock_irqrestore(&pams_proc_lock, flags);
			kfree(new_pp->chunk_cold);
			kfree(new_pp);
			return pp;
		}
	}
	if (pams_proc_ht_count >= PAMS_MAX_TRACKED) {
		spin_unlock_irqrestore(&pams_proc_lock, flags);
		kfree(new_pp->chunk_cold);
		kfree(new_pp);
		return NULL;
	}
	hlist_add_head_rcu(&new_pp->node, &pams_proc_ht[bucket]);
	pams_proc_ht_count++;
	spin_unlock_irqrestore(&pams_proc_lock, flags);
	return new_pp;
}

/* =========================================================================
 * Lockless static rings + irq_work bridge.
 * Producers may be in IRQ-off / spinlock context: they never take spin_lock(),
 * only spin_trylock_irqsave() with bounded fallback (drop on contention).
 * irq_work callback runs in hard-IRQ context (not holding scheduler locks),
 * where wake_up_process() is explicitly allowed.
 * ========================================================================= */
struct pams_s_req {
	u32 tgid;
	u32 jobs;
	unsigned long mm_key;
};

struct pams_pf_req {
	u32 tgid;
	unsigned long mm_key;
	u32 source;	/* 1=ttwu, 2=binder, 3=sysfs manual */
};

static struct pams_s_req pams_s_ring[PAMS_S_RING_SIZE];
static unsigned int pams_s_ring_head, pams_s_ring_tail;
static DEFINE_SPINLOCK(pams_s_ring_lock);

#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
static struct pams_pf_req pams_pf_ring[PAMS_PF_RING_SIZE];
static unsigned int pams_pf_ring_head, pams_pf_ring_tail;
static DEFINE_SPINLOCK(pams_pf_ring_lock);
#endif

static DECLARE_WAIT_QUEUE_HEAD(pams_s_wait);
#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
static DECLARE_WAIT_QUEUE_HEAD(pams_pf_wait);
#endif

static struct irq_work pams_s_irq_work;
#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
static struct irq_work pams_pf_irq_work;
#endif

static void pams_s_irq_work_fn(struct irq_work *w)
{
	struct task_struct *t = READ_ONCE(pams_s_kthread);

	if (t)
		wake_up_process(t);
}

static void pams_kick_s_kthread(void)
{
	/* Only queue irq_work once kthreads exist; irq_work_queue is safe from
	 * any atomic context (including IRQ-off and spinlock held). */
	if (atomic_read(&pams_init_done))
		irq_work_queue(&pams_s_irq_work);
}

#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
static void pams_pf_irq_work_fn(struct irq_work *w)
{
	struct task_struct *t = READ_ONCE(pams_pf_kthread);

	if (t)
		wake_up_process(t);
}

static void pams_kick_pf_kthread(void)
{
	if (atomic_read(&pams_init_done))
		irq_work_queue(&pams_pf_irq_work);
}
#endif

/* Per-tgid lockless hints (S6 wake timestamp + F4 prefetch rate limit).
 * Each slot is claimed by one tgid at a time; mismatched tag simply means
 * "not present" (benign hash collision only drops a hint, never correctness). */
struct pams_hint {
	atomic_long_t tgid_tag;
	atomic_long_t last_wake_ms;
	atomic_long_t pf_next_ms;
};

static struct pams_hint pams_hints[PAMS_HINT_SIZE];
/* Lockless integer mm_key hint per tgid hash slot (never stores raw pointers -> zero UAF). */
static atomic_long_t pams_hint_mm_keys[PAMS_HINT_SIZE];

static bool pams_recently_woken(u32 tgid, u64 window_ms, u64 now_ms)
{
	u32 h;
	long tag, last;

	if (!tgid || !window_ms)
		return false;
	h = hash_32(tgid, PAMS_HINT_BITS) & PAMS_HINT_MASK;
	tag = atomic_long_read(&pams_hints[h].tgid_tag);
	if (tag != (long)tgid)
		return false;
	last = atomic_long_read(&pams_hints[h].last_wake_ms);
	if (last <= 0 || now_ms < (u64)last)
		return false;
	return (now_ms - (u64)last) < window_ms;
}

/* Per-process holdoff: combines lockless tgid hint hash AND exact per-proc
 * last_wake_ms / last_cpu_active_ms (immune to hash collisions in the hint table). */
static bool pams_proc_in_holdoff(struct pams_proc *pp, u32 tgid, u64 window_ms, u64 now_ms)
{
	u64 last;

	if (!window_ms)
		return false;
	if (pams_recently_woken(tgid, window_ms, now_ms))
		return true;
	if (!pp)
		return false;
	last = READ_ONCE(pp->last_wake_ms);
	if (last && now_ms >= last && (now_ms - last) < window_ms)
		return true;
	last = READ_ONCE(pp->last_cpu_active_ms);
	if (last && now_ms >= last && (now_ms - last) < window_ms)
		return true;
	return false;
}

/* =========================================================================
 * S8 / freezer helpers (process context only)
 * ========================================================================= */
static bool pams_is_task_frozen(struct task_struct *task)
{
	if (!task || (task->flags & PF_KTHREAD))
		return false;
	/* cgroup v2 frozen (task->frozen set in cgroup_enter_frozen), PM suspend freezer PF_FROZEN */
	if (cgroup_task_frozen(task) || task->frozen || (task->flags & PF_FROZEN))
		return true;
	/* cgroup v1 legacy freezer: only count when actually sleeping/stopped (frozen) */
	if (cgroup_freezing(task)) {
		unsigned int st = READ_ONCE(task->state);

		if (st & (TASK_INTERRUPTIBLE | TASK_KILLABLE | TASK_STOPPED | __TASK_STOPPED | TASK_UNINTERRUPTIBLE))
			return true;
	}
	return false;
}

/* Stricter check used by S4 active pageout of frozen targets:
 * Only targets that are FULLY frozen (cgroup_task_frozen / task->frozen / PF_FROZEN),
 * NOT merely "freezing in progress". Returns false if target has begun to thaw. */
static bool pams_task_fully_frozen(struct task_struct *task)
{
	if (!task || (task->flags & (PF_KTHREAD | PF_EXITING)))
		return false;
	return !!(cgroup_task_frozen(task) || task->frozen || (task->flags & PF_FROZEN));
}

static struct task_struct *pams_get_leader_by_tgid(u32 tgid)
{
	struct task_struct *t, *leader = NULL;

	if (!tgid)
		return NULL;
	rcu_read_lock();
	t = find_task_by_vpid(tgid);
	if (t) {
		leader = t->group_leader ? t->group_leader : t;
		if (leader->pid != (pid_t)tgid)
			leader = t;
		get_task_struct(leader);
	}
	rcu_read_unlock();
	return leader;
}

/* Pin mm of tracked process and compute fresh S8 bits. */
static struct mm_struct *pams_pin_mm_for_proc(struct pams_proc *pp, u32 *s8_out)
{
	struct task_struct *task;
	struct mm_struct *mm = NULL;
	u32 tgid = READ_ONCE(pp->tgid);
	unsigned long flags;
	short adj = OOM_SCORE_ADJ_DEFAULT;
	u32 bits = 0;
	bool frozen;
	struct sighand_struct *sighand;

	if (s8_out)
		*s8_out = BIT(0);
	task = pams_get_leader_by_tgid(tgid);
	if (!task)
		return NULL;

	task_lock(task);
	if (!(task->flags & (PF_EXITING | PF_KTHREAD)) && task->mm &&
	    (unsigned long)task->mm == READ_ONCE(pp->mm_key)) {
		mm = task->mm;
		if (!mmget_not_zero(mm))
			mm = NULL;
	}
	task_unlock(task);

	if (!mm) {
		put_task_struct(task);
		return NULL;
	}

	frozen = pams_is_task_frozen(task);
	sighand = lock_task_sighand(task, &flags);
	if (sighand) {
		if (task->signal) {
			adj = task->signal->oom_score_adj;
			if (signal_group_exit(task->signal))
				bits |= BIT(0);
		}
		unlock_task_sighand(task, &flags);
	} else {
		bits |= BIT(0);
	}
	if (adj < atomic_read(&pams_cfg.min_oom_score_adj))
		bits |= BIT(1);
	if (frozen)
		bits |= BIT(2);

	/* Map frozen background to table entry 4 (S4/S5 allowed, F off) only
	 * if no exit / no critical flags. */
	if (bits == BIT(2)) {
		if (s8_out)
			*s8_out = 4U;
	} else if (s8_out) {
		*s8_out = bits & 7U;
	}

	put_task_struct(task);
	return mm;
}

/* S8 table lookup (C1). */
static inline u8 pams_s8_lookup(u32 s8)
{
	return pams_s8_tbl[s8 & 7U];
}

/* =========================================================================
 * S0 capability snapshot refresh (called only by pamsd sampler kthread)
 * ========================================================================= */
static void pams_refresh_caps_now(void)
{
	bool swap_present = false, is_zram = false, has_backing = false;
	unsigned int caps = 0;
	u64 bd_writes = 0;
	static u64 prev_bd_writes;
	static bool prev_bd_valid;
	enum pams_mode old_mode, new_mode;
	unsigned long used_bytes = 0;
	struct swap_info_struct *sis;

	spin_lock(&swap_lock);
	plist_for_each_entry(sis, &swap_active_head, list) {
		if ((sis->flags & (SWP_USED | SWP_WRITEOK)) == (SWP_USED | SWP_WRITEOK)) {
			swap_present = true;
			break;
		}
	}
	spin_unlock(&swap_lock);

	pams_zram_refresh_caps(&is_zram, &has_backing, &bd_writes, &used_bytes);
	(void)used_bytes;

	if (swap_present)
		caps |= PAMS_CAP_SWAP;
	if (swap_present && is_zram)
		caps |= PAMS_CAP_ZRAM;
	if (swap_present && is_zram && has_backing)
		caps |= PAMS_CAP_BACKING;

	/*
	 * v7.2: external writeback_store() requests are taken over by PAMS's own
	 * engine (or serialized via pp_in_progress when hook is off), so we no
	 * longer guess external writeback activity from bd_writes deltas to skip
	 * PAMS work. PAMS_CAP_BD_WRITES is never set.
	 */
	(void)prev_bd_writes;
	(void)prev_bd_valid;

	new_mode = (enum pams_mode)pams_mode_tbl[!!(caps & PAMS_CAP_SWAP)]
						[!!(caps & PAMS_CAP_ZRAM)]
						[!!(caps & PAMS_CAP_BACKING)];
	old_mode = (enum pams_mode)(atomic_read(&pams_mode_snap) & 3);
	atomic_set(&pams_caps_snap, (int)caps);
	atomic_set(&pams_mode_snap, (int)new_mode);
	if (new_mode != old_mode) {
		PAMS_INC(mode_changes);
		pr_info("PAMS: mode %d -> %d (caps=0x%x)\n", old_mode, new_mode, caps);
	}
}

static inline enum pams_mode pams_get_mode(void)
{
	return (enum pams_mode)(atomic_read(&pams_mode_snap) & 3);
}

static inline bool pams_has_cap(unsigned int mask)
{
	return (atomic_read(&pams_caps_snap) & mask) == mask;
}

/* =========================================================================
 * S1 / S2 periodic process sampling and coldness grading
 * ========================================================================= */
static u64 pams_read_group_cpu_and_faults(struct task_struct *leader, u64 *faults_out)
{
	u64 exec_ns = 0;
	unsigned long flags;
	struct signal_struct *sig = READ_ONCE(leader->signal);
	struct sighand_struct *sighand;

	*faults_out = 0;
	if (!sig)
		return 0;

	/*
	 * v7.2 CRITICAL FIX: v7.1 declared `struct task_cputime cputime = {0,0,0}`
	 * and NEVER populated it, so this function returned 0 forever and
	 * cpu_low was permanently true for every process (any process that did
	 * not fault constantly was graded COLD/FRIGID and fed to S4/S5).
	 *
	 * Use sig->sum_sched_runtime + sum of live threads' se.sum_exec_runtime:
	 * - unit is ALWAYS nanoseconds regardless of VIRT_CPU_ACCOUNTING_*;
	 * - kernel/exit.c:154 accumulates tsk->se.sum_exec_runtime into
	 *   sig->sum_sched_runtime on thread exit, so exited threads are included.
	 * Read both under sighand->siglock so thread exits (which take siglock)
	 * cannot cause double-counting or under-counting between sig->sum and
	 * the live thread list.
	 */
	rcu_read_lock();
	sighand = lock_task_sighand(leader, &flags);
	if (sighand) {
		struct task_struct *t;

		exec_ns = READ_ONCE(sig->sum_sched_runtime);
		*faults_out = sig->min_flt + sig->maj_flt;
		for_each_thread(leader, t) {
			if (!(READ_ONCE(t->exit_state) || (READ_ONCE(t->flags) & PF_EXITING))) {
				exec_ns += READ_ONCE(t->se.sum_exec_runtime);
				*faults_out += READ_ONCE(t->min_flt) + READ_ONCE(t->maj_flt);
			}
		}
		unlock_task_sighand(leader, &flags);
	} else {
		/*
		 * Process is exiting (sighand == NULL). Never call thread_group_cputime()
		 * here because it dereferences tsk->signal without a lock. Read only
		 * plain scalar fields on the pinned leader task_struct (always alive
		 * under caller's reference).
		 */
		exec_ns = READ_ONCE(leader->se.sum_exec_runtime);
		*faults_out = READ_ONCE(leader->min_flt) + READ_ONCE(leader->maj_flt);
	}
	rcu_read_unlock();
	return exec_ns;
}

static void pams_s2_grade(struct pams_proc *pp, bool is_frozen, bool cpu_low,
			  bool pf_low, u64 now_ms)
{
	u64 cold_min_ms = (u64)atomic_read(&pams_cfg.cold_min_ms);
	u64 frigid_ms = (u64)atomic_read(&pams_cfg.frigid_ms);
	u64 dur_ms = 0;
	unsigned int band = 0;

	if (frigid_ms < cold_min_ms)
		frigid_ms = cold_min_ms;

	if (is_frozen || (cpu_low && pf_low)) {
		if (is_frozen) {
			/* Freezer bypass: treat cold as already lasting cold_min_ms. */
			if (!pp->cold_since_ms) {
				PAMS_INC(frozen_bypass);
				pp->cold_since_ms = now_ms > cold_min_ms ?
					now_ms - cold_min_ms : 1;
			}
		} else if (!pp->cold_since_ms) {
			pp->cold_since_ms = now_ms;
		}
	} else if (!is_frozen && pams_recently_woken(pp->tgid,
			(u64)atomic_read(&pams_cfg.wake_holdoff_ms), now_ms)) {
		/* S6 wakeup signal: process woke within holdoff window -> not cold,
		 * reset to HOT. (pams_recently_woken is pure atomic reads, safe.) */
		pp->cold_since_ms = 0;
	} else {
		pp->cold_since_ms = 0;
	}

	if (pp->cold_since_ms)
		dur_ms = (now_ms >= pp->cold_since_ms) ? (now_ms - pp->cold_since_ms) : 0;

	if (dur_ms >= frigid_ms)
		band = 2;
	else if (dur_ms >= cold_min_ms)
		band = 1;

	/* Lookup table indexed by [frozen][cpu_low][pf_low][duration_band].
	 * Note band==2 only differs from band==1 in frigid duration, applied via
	 * small nested static table for clarity (still pure lookup, no if-else). */
	{
		static const u8 s2_tbl[2][2][2][3] = {
			{
				/* !frozen, cpu_high -> HOT (S2: hot if cpu high OR pf high) */
				{ { PAMS_GRADE_HOT, PAMS_GRADE_HOT, PAMS_GRADE_HOT },
				  { PAMS_GRADE_HOT, PAMS_GRADE_HOT, PAMS_GRADE_HOT } },
				/* !frozen, cpu_low: pf_high -> HOT (pf high means active);
				 * pf_low -> WARM if duration < cold_min, else COLD / FRIGID. */
				{ { PAMS_GRADE_HOT, PAMS_GRADE_HOT, PAMS_GRADE_HOT },
				  { PAMS_GRADE_WARM, PAMS_GRADE_COLD, PAMS_GRADE_FRIGID } },
			},
			{
				/* frozen: COLD immediately (band 0/1), FRIGID after frigid_ms */
				{ { PAMS_GRADE_COLD, PAMS_GRADE_COLD, PAMS_GRADE_FRIGID },
				  { PAMS_GRADE_COLD, PAMS_GRADE_COLD, PAMS_GRADE_FRIGID } },
				{ { PAMS_GRADE_COLD, PAMS_GRADE_COLD, PAMS_GRADE_FRIGID },
				  { PAMS_GRADE_COLD, PAMS_GRADE_COLD, PAMS_GRADE_FRIGID } },
			},
		};

		pp->grade = s2_tbl[is_frozen ? 1 : 0][cpu_low ? 1 : 0][pf_low ? 1 : 0][band];
		if (!is_frozen && pp->cold_since_ms == 0)
			pp->grade = PAMS_GRADE_HOT;
	}
}

static void pams_collect_one_process(struct task_struct *leader, u64 now_ms)
{
	struct mm_struct *mm = NULL;
	struct pams_proc *pp;
	unsigned long rss;
	u64 cpu_ns, faults = 0, dt_ms, dt_ns = 0, d_cpu = 0;
	bool cpu_low = true, pf_low = true, is_frozen, adj_low = false;
	short adj = OOM_SCORE_ADJ_DEFAULT;
	unsigned long flags;
	struct sighand_struct *sighand;
	u32 tgid;

	if ((leader->flags & (PF_KTHREAD | PF_EXITING)) || leader->pid != leader->tgid)
		return;

	task_lock(leader);
	if (leader->mm && leader->signal && !signal_group_exit(leader->signal)) {
		mm = leader->mm;
		if (!mmget_not_zero(mm))
			mm = NULL;
	}
	task_unlock(leader);
	if (!mm)
		return;

	tgid = leader->tgid;
	pp = pams_find_or_create_proc((unsigned long)mm, tgid);
	if (!pp) {
		mmput(mm);
		return;
	}

	sighand = lock_task_sighand(leader, &flags);
	if (sighand) {
		if (leader->signal)
			adj = leader->signal->oom_score_adj;
		unlock_task_sighand(leader, &flags);
	} else {
		adj_low = true;
	}

	rss = get_mm_rss(mm);
	cpu_ns = pams_read_group_cpu_and_faults(leader, &faults);
	is_frozen = pams_is_task_frozen(leader);
	if (adj < atomic_read(&pams_cfg.min_oom_score_adj))
		adj_low = true;

	spin_lock_irqsave(&pams_proc_lock, flags);
	{
		u64 prev_cpu = pp->last_cpu_ns;
		u64 prev_flt = pp->last_faults;
		u64 prev_ms = pp->last_sample_ms;
		bool prev_valid = pp->have_sample;
		u32 h_hint = hash_32(tgid, PAMS_HINT_BITS) & PAMS_HINT_MASK;

		atomic_long_set(&pams_hint_mm_keys[h_hint], (long)(unsigned long)mm);

		if (!prev_valid) {
			/* First sample: baseline only, grade stays HOT/WARM until
			 * a full sampling interval has elapsed. */
			cpu_low = false;
			pf_low = false;
			pp->grade = PAMS_GRADE_WARM;
			pp->cold_since_ms = 0;
		} else {
			dt_ms = (now_ms > prev_ms) ? (now_ms - prev_ms) : 1;
			dt_ns = dt_ms * 1000000ULL;
			d_cpu = (cpu_ns >= prev_cpu) ? (cpu_ns - prev_cpu) : 0;
			{
				u64 d_flt = (faults >= prev_flt) ? (faults - prev_flt) : 0;
				u64 cpu_thr = (u64)atomic_read(&pams_cfg.cpu_low_pct) * dt_ns;
				u64 pf_thr = (u64)atomic_read(&pams_cfg.pf_low_per_sec) * dt_ms;

				cpu_low = (d_cpu * 100ULL) < cpu_thr;
				pf_low = (d_flt * 1000ULL) < pf_thr;
			}
		}
		pp->last_cpu_ns = cpu_ns;
		pp->last_faults = faults;
		pp->last_sample_ms = now_ms;
		if (!cpu_low && prev_valid)
			WRITE_ONCE(pp->last_cpu_active_ms, now_ms);
		pp->have_sample = true;
		pp->rss_pages = rss;
		pp->s8_bits = (adj_low ? BIT(1) : 0U) | (is_frozen ? BIT(2) : 0U);

		pams_s2_grade(pp, is_frozen, cpu_low, pf_low, now_ms);
	}
	spin_unlock_irqrestore(&pams_proc_lock, flags);

	WRITE_ONCE(pp->tgid, tgid);
	mmput(mm);
	pams_proc_put(pp);

	if (adj < 0 && dt_ns > 0 && d_cpu > (15ULL * dt_ns) / 100ULL)
		WRITE_ONCE(pams_fg_active_until, jiffies + msecs_to_jiffies(2000));
}


/* =========================================================================
 * S7 gate, budgets and zram memory cap
 * ========================================================================= */
static bool pams_zram_mem_below_cap(void)
{
	unsigned long used_bytes = pams_zram_get_swap_mem_used_bytes();
	unsigned long total_bytes = (unsigned long)totalram_pages << PAGE_SHIFT;
	unsigned int max_pct = (unsigned int)atomic_read(&pams_cfg.zram_mem_max_pct);
	u64 pct;

	if (!used_bytes || !total_bytes)
		return true;
	if (!max_pct)
		max_pct = 1;
	pct = div64_u64((u64)used_bytes * 100ULL, (u64)total_bytes);
	return pct < max_pct;
}

/*
 * S7 gate, watermark driven.
 *
 * Old behaviour only allowed S4/S5 when the process pool had a lot of cold
 * RSS or MemAvailable fell under a fixed percentage of total RAM, which made
 * the engine sit idle most of the time. The watermark is now expressed in
 * absolute megabytes (target_avail_mb) so the engine keeps pushing cold pages
 * into zram until MemAvailable is lifted back above the target, then stops.
 *
 * S4/S5 are allowed when ANY of the following holds:
 *   - force (explicit sysfs request),
 *   - MemAvailable < target_avail_mb (memory below target watermark),
 *   - cold_rss >= cold_rss_high_mb (large pool of cold processes),
 *   - MemAvailable < mem_low_watermark_pct % of total RAM (legacy hard floor).
 */
static bool pams_s7_gate_pass(bool force)
{
	unsigned long total_mb, cold_thresh_mb, cold_rss_mb, avail_mb, target_mb;
	long avail_pages = si_mem_available();
	unsigned int mem_pct;
	bool under_target, huge_cold_pool, under_floor;

	if (force)
		return true;

	total_mb = totalram_pages >> (20 - PAGE_SHIFT);
	avail_mb = (avail_pages > 0) ? ((unsigned long)avail_pages >> (20 - PAGE_SHIFT)) : 0UL;
	cold_thresh_mb = (unsigned long)atomic_read(&pams_cfg.cold_rss_high_mb);
	cold_rss_mb = READ_ONCE(pams_total_cold_rss_pages) >> (20 - PAGE_SHIFT);
	mem_pct = (unsigned int)atomic_read(&pams_cfg.mem_low_watermark_pct);
	target_mb = (unsigned long)atomic_read(&pams_cfg.target_avail_mb);

	under_target = (target_mb > 0 && avail_mb < target_mb);
	huge_cold_pool = (cold_thresh_mb > 0 && cold_rss_mb >= cold_thresh_mb);
	under_floor = (mem_pct > 0 && total_mb > 0 &&
		       avail_mb * 100UL < total_mb * mem_pct);

	if (!(under_target || huge_cold_pool || under_floor)) {
		PAMS_INC(s7_gate_skip);
		PAMS_INC(s4_watermark_skip);
		return false;
	}
	return true;
}

static unsigned long pams_budget_consume(atomic_long_t *budget, unsigned long want)
{
	long cur, next;

	while (want) {
		cur = atomic_long_read(budget);
		if (cur <= 0)
			return 0;
		next = (cur >= (long)want) ? (cur - (long)want) : 0;
		if (atomic_long_cmpxchg(budget, cur, next) == cur)
			return min_t(unsigned long, want, (unsigned long)cur);
		cpu_relax();
	}
	return 0;
}

/*
 * Per-context ->pte_hole() callbacks.
 * In Linux 4.19 pagewalk.c, pmd_none() entries and gaps outside VMAs do NOT call
 * pmd_entry(); they only call pte_hole() and then jump directly to `end` of the
 * hole (up to PMD/PUD size). Recording last_addr = min(end, chunk_end) lets
 * walk_page_range skip the whole hole natively instead of our outer loop
 * re-invoking walk_page_range() every 4KB over sparse page tables.
 * NOTE: each walker context has a DIFFERENT struct layout; never type-pun them.
 */

/* =========================================================================
 * S3 / S4 SAFE PAGE ISOLATION (ZERO PTE MODIFICATIONS - NEVER UNMAP OR ALTER PTE)
 *
 * ROOT-CAUSE FIX for the bootloop in previous build:
 * Previous code called ptep_clear_flush() inside S4 thinking it cleared the
 * "young" bit. In Linux, ptep_clear_flush() actually calls ptep_get_and_clear()
 * (it REMOVES the mapping from the PTE and sets it to 0) and flushes TLB, and the
 * old code then skipped swap-out with "continue". That destroyed live PTEs of
 * active processes -> next access faulted in a blank zero page -> data loss,
 * critical service crashes and bootloops.
 *
 * New hard rule enforced here:
 *   - PAMS NEVER calls PTE-removal or PTE-rewrite helpers on any mapped PTE.
 *     Page tables are treated as READ-ONLY by PAMS!
 *   - S3 demotion: only clears page->flags referenced/young (ClearPageReferenced,
 *     test_and_clear_page_young) and calls native deactivate_page() /
 *     deactivate_file_page() outside ptl and outside mmap_sem.
 *   - S4 active swap-out: isolates LRU pages via native isolate_lru_page() while
 *     holding mmap_sem (spin-lock only, no IO), then RELEASES mmap_sem BEFORE
 *     calling native reclaim_pages() (identical to MADV_PAGEOUT's native
 *     shrink_page_list path, which performs its own page lock, reference check,
 *     page_check_references PTE young check, add_to_swap, try_to_unmap and IO).
 * ========================================================================= */

struct pams_demote_ctx {
	struct page *pages[64];
	unsigned int nr;
	unsigned long scanned;
	unsigned long scan_limit;
	unsigned long chunk_end;
	unsigned long last_addr;
	unsigned long demote_budget;
	bool demote_anon;
	bool demote_file;
};

static int pams_s3_hole(unsigned long addr, unsigned long end, struct mm_walk *walk)
{
	struct pams_demote_ctx *ctx = walk->private;

	(void)addr;
	ctx->last_addr = min_t(unsigned long, end, ctx->chunk_end);
	return 0;
}

static int pams_s3_collect_pmd(pmd_t *pmd, unsigned long addr, unsigned long end,
			       struct mm_walk *walk)
{
	struct pams_demote_ctx *ctx = walk->private;
	struct mm_struct *mm = walk->mm;
	struct vm_area_struct *vma = walk->vma;
	pte_t *pte, *orig_pte;
	spinlock_t *ptl;

	end = min_t(unsigned long, end, min(pmd_addr_end(addr, end), ctx->chunk_end));
	if (ctx->nr >= ARRAY_SIZE(ctx->pages) || ctx->demote_budget == 0 ||
	    ctx->scanned >= ctx->scan_limit) {
		ctx->last_addr = addr;
		return -EAGAIN;
	}
	if (!vma || !can_madv_lru_vma(vma) ||
	    (vma->vm_flags & (VM_IO | VM_PFNMAP | VM_HUGETLB | VM_MIXEDMAP | VM_LOCKED))) {
		ctx->last_addr = end;
		return 0;
	}
	if (pmd_none(*pmd) || pmd_trans_unstable(pmd)) {
		ctx->last_addr = end;
		return 0;
	}
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
	if (pmd_trans_huge(*pmd)) {
		ctx->last_addr = end;
		return 0;
	}
#endif
	if (pmd_devmap(*pmd)) {
		ctx->last_addr = end;
		return 0;
	}
	if (end <= addr) {
		ctx->last_addr = end;
		return 0;
	}

	pte = pte_offset_map_lock(mm, pmd, addr, &ptl);
	orig_pte = pte;
	for (; addr < end; pte++, addr += PAGE_SIZE) {
		pte_t ptent = READ_ONCE(*pte);
		struct page *page;
		bool is_file;

		if (ctx->nr >= ARRAY_SIZE(ctx->pages) || ctx->demote_budget == 0 ||
		    ctx->scanned >= ctx->scan_limit)
			break;
		ctx->scanned++;
		if (!pte_present(ptent))
			continue;
		page = vm_normal_page(vma, addr, ptent);
		if (!page || !get_page_unless_zero(page))
			continue;
		if (!PageLRU(page) || PageUnevictable(page) || PageMlocked(page) ||
		    PageCompound(page) || page_mapcount(page) != 1) {
			put_page(page);
			continue;
		}
		is_file = page_is_file_cache(page);
		if ((is_file && !ctx->demote_file) || (!is_file && !ctx->demote_anon)) {
			put_page(page);
			continue;
		}
		/* S3 MADV_COLD-equivalent aging: clear PTE Access Flag (young) safely via
		 * ptep_test_and_clear_young() (atomic cmpxchg to pte_mkold, mapping stays
		 * 100% intact; never calls ptep_get_and_clear / ptep_clear_flush) and clear
		 * page->flags referenced/young. This prevents kswapd from re-activating
		 * demoted pages on its next scan (page_check_references sees old PTE). */
		ptep_test_and_clear_young(vma, addr, pte);
		ClearPageReferenced(page);
		test_and_clear_page_young(page);
		ctx->pages[ctx->nr++] = page;
		ctx->demote_budget--;
	}
	ctx->last_addr = addr;
	pte_unmap_unlock(orig_pte, ptl);
	return (ctx->nr >= ARRAY_SIZE(ctx->pages) || ctx->demote_budget == 0 ||
		ctx->scanned >= ctx->scan_limit) ? -EAGAIN : 0;
}

static const struct mm_walk_ops pams_s3_collect_ops = {
	.pmd_entry = pams_s3_collect_pmd,
	.pte_hole = pams_s3_hole,
};

static unsigned long pams_s3_demote_mm(struct mm_struct *mm, struct pams_proc *pp,
				       unsigned long budget, bool force)
{
	struct pams_demote_ctx ctx;
	enum pams_mode mode = pams_get_mode();
	u32 tgid = pp ? READ_ONCE(pp->tgid) : 0;
	unsigned int passes = 0;
	unsigned long demoted_total = 0;

	if (!budget)
		return 0;

	memset(&ctx, 0, sizeof(ctx));
	ctx.demote_anon = !!(pams_s3_mode_tbl[mode] & 0x1);
	ctx.demote_file = !!(pams_s3_mode_tbl[mode] & 0x2);

	while (passes++ < 16 && budget > 0) {
		unsigned int i, nr_now;
		unsigned long end, start;

		if (!force) {
			u64 w_ms = (u64)atomic_read(&pams_cfg.wake_holdoff_ms);
			if (tgid && pams_proc_in_holdoff(pp, tgid, w_ms, pams_now_ms()))
				break;
		}

		if (!down_read_trylock(&mm->mmap_sem)) {
			if (passes > 4)
				break;
			msleep(10);
			continue;
		}
		end = min_t(unsigned long, mm->highest_vm_end, TASK_SIZE);
		start = pp ? READ_ONCE(pp->s3_cursor) : 0;
		if (!end || start >= end)
			start = 0;

		{
			unsigned long cursor = start;
			unsigned int inner_loops = 0;
			unsigned long pass_budget = min_t(unsigned long, budget, 512UL);

			ctx.nr = 0;
			ctx.scanned = 0;
			ctx.scan_limit = 16384UL;
			ctx.demote_budget = pass_budget;
			ctx.last_addr = cursor;

			while (cursor < end && ctx.nr < ARRAY_SIZE(ctx.pages) &&
			       ctx.scanned < ctx.scan_limit && ctx.demote_budget > 0 &&
			       inner_loops++ < 64) {
				struct vm_area_struct *vma = find_vma(mm, cursor);
				unsigned long vma_end, sub;

				if (!vma) {
					cursor = end;
					break;
				}
				if (cursor < vma->vm_start)
					cursor = vma->vm_start;
				if (cursor >= end)
					break;
				vma_end = min_t(unsigned long, end, vma->vm_end);
				if (!can_madv_lru_vma(vma) ||
				    (vma->vm_flags & (VM_IO | VM_PFNMAP | VM_HUGETLB | VM_MIXEDMAP | VM_LOCKED))) {
					cursor = vma_end;
					continue;
				}
				sub = cursor;
				while (sub < vma_end && ctx.nr < ARRAY_SIZE(ctx.pages) &&
				       ctx.scanned < ctx.scan_limit && ctx.demote_budget > 0) {
					unsigned long next_sub;

					ctx.chunk_end = min_t(unsigned long, vma_end, sub + 256UL * PAGE_SIZE);
					ctx.last_addr = sub;
					walk_page_range(mm, sub, ctx.chunk_end, &pams_s3_collect_ops, &ctx);
					next_sub = max_t(unsigned long, ctx.last_addr, sub + PAGE_SIZE);
					sub = min_t(unsigned long, ctx.chunk_end, next_sub);
				}
				/* If batch budget filled mid-VMA, preserve exact cursor. */
				if (sub < vma_end && (ctx.nr >= ARRAY_SIZE(ctx.pages) ||
						     ctx.scanned >= ctx.scan_limit || ctx.demote_budget == 0)) {
					cursor = sub;
					break;
				}
				cursor = vma_end;
			}
			if (pp)
				WRITE_ONCE(pp->s3_cursor, (cursor >= end) ? 0UL : cursor);
		}
		up_read(&mm->mmap_sem);

		nr_now = ctx.nr;
		if (!nr_now)
			break;

		lru_add_drain();
		for (i = 0; i < nr_now; i++) {
			struct page *pg = ctx.pages[i];

			if (PageLRU(pg) && page_is_file_cache(pg))
				deactivate_file_page(pg);
			deactivate_page(pg);
			put_page(pg);
			ctx.pages[i] = NULL;
		}
		demoted_total += nr_now;
		budget = (budget > nr_now) ? (budget - nr_now) : 0;
		PAMS_ADD(demoted_pages, nr_now);
		cond_resched();
	}
	return demoted_total;
}

/* S4: native isolate_lru_page() under mmap_sem -> release mmap_sem -> reclaim_pages().
 * Never touches PTEs. Never calls reclaim_pages while holding mmap_sem. */
#define PAMS_S4_ISO_CHUNK	256U

static int pams_s5_mark_for_mm(struct mm_struct *mm, struct pams_proc *pp,
			       unsigned long budget, bool force);

struct pams_s4_iso_ctx {
	struct list_head list;
	unsigned int nr;
	unsigned long try_budget;
	unsigned long chunk_end;
	unsigned long last_addr;
	/* v7: per-chunk coldness time accounting */
	struct pams_proc *pp;
	u64 now_ms;
	u64 cold_min_ms;
	unsigned long cold_skips;
	unsigned long refreshed;
};

static int pams_s4_hole(unsigned long addr, unsigned long end, struct mm_walk *walk)
{
	struct pams_s4_iso_ctx *ctx = walk->private;

	(void)addr;
	ctx->last_addr = min_t(unsigned long, end, ctx->chunk_end);
	return 0;
}

/*
 * Chunk cold-clock helpers.
 *
 * slot = (addr >> PAMS_CHUNK_SHIFT) & PAMS_CHUNK_MASK
 * tag  = addr >> (PAMS_CHUNK_SHIFT + LOG2(PAMS_CHUNK_SLOTS))
 * value = (tag << 40) | stamp_ms
 *
 * A chunk's clock is (re)started at the moment we observe a young page in it,
 * or the first time we ever look at it. Only when the stored tag still
 * matches and the clock has been running for cold_min_ms may the chunk be
 * handed to S4. A page can therefore never be swapped out in the round its
 * young bit got cleared.
 */
#define PAMS_TAG_SHIFT		(PAMS_CHUNK_SHIFT + 10U)
#define PAMS_STAMP_BITS		40U
#define PAMS_STAMP_MASK		((1ULL << PAMS_STAMP_BITS) - 1ULL)

static inline void pams_chunk_touch(struct pams_proc *pp, unsigned long addr,
				    u64 now_ms)
{
	unsigned long slot;
	u64 tag;

	if (!pp || !pp->chunk_cold)
		return;
	slot = (addr >> PAMS_CHUNK_SHIFT) & PAMS_CHUNK_MASK;
	tag = (u64)addr >> PAMS_TAG_SHIFT;
	atomic64_set(&pp->chunk_cold[slot],
		     (long)((tag << PAMS_STAMP_BITS) | (now_ms & PAMS_STAMP_MASK)));
}

/* Start a chunk's cold clock only when it is not already running. */
static inline void pams_chunk_ensure(struct pams_proc *pp, unsigned long addr,
				     u64 now_ms)
{
	unsigned long slot;
	u64 tag, cur, want;

	if (!pp || !pp->chunk_cold)
		return;
	slot = (addr >> PAMS_CHUNK_SHIFT) & PAMS_CHUNK_MASK;
	tag = (u64)addr >> PAMS_TAG_SHIFT;
	cur = (u64)atomic64_read(&pp->chunk_cold[slot]);
	if (cur && (cur >> PAMS_STAMP_BITS) == tag)
		return;		/* clock already running for this chunk */
	want = (tag << PAMS_STAMP_BITS) | (now_ms & PAMS_STAMP_MASK);
	atomic64_cmpxchg(&pp->chunk_cold[slot], (long)cur, (long)want);
}

/* Returns 1 when the chunk is known cold for at least cold_min_ms. */
static inline int pams_chunk_is_cold(struct pams_proc *pp, unsigned long addr,
				     u64 now_ms, u64 cold_min_ms)
{
	unsigned long slot;
	u64 tag, val, stored_tag, stamp;

	if (!pp || !pp->chunk_cold)
		return 1;	/* no tracking table: fall back to caller policy */
	slot = (addr >> PAMS_CHUNK_SHIFT) & PAMS_CHUNK_MASK;
	tag = (u64)addr >> PAMS_TAG_SHIFT;
	val = (u64)atomic64_read(&pp->chunk_cold[slot]);
	stored_tag = val >> PAMS_STAMP_BITS;
	stamp = val & PAMS_STAMP_MASK;
	if (!val || stored_tag != tag)
		return 0;	/* never seen: clock must start first */
	if (now_ms < stamp)
		return 0;
	return (now_ms - stamp) >= cold_min_ms;
}

static int pams_s4_collect_pmd(pmd_t *pmd, unsigned long addr, unsigned long end,
			       struct mm_walk *walk)
{
	struct pams_s4_iso_ctx *ctx = walk->private;
	struct mm_struct *mm = walk->mm;
	struct vm_area_struct *vma = walk->vma;
	pte_t *pte, *orig_pte;
	spinlock_t *ptl;

	end = min_t(unsigned long, end, min(pmd_addr_end(addr, end), ctx->chunk_end));
	if (ctx->try_budget == 0) {
		ctx->last_addr = addr;
		return -EAGAIN;
	}
	if (!vma || !vma_is_anonymous(vma) || !can_madv_lru_vma(vma) ||
	    (vma->vm_flags & (VM_IO | VM_PFNMAP | VM_HUGETLB | VM_MIXEDMAP | VM_LOCKED | VM_SPECIAL))) {
		ctx->last_addr = end;
		return 0;
	}
	if (pmd_none(*pmd) || pmd_trans_unstable(pmd)) {
		ctx->last_addr = end;
		return 0;
	}
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
	if (pmd_trans_huge(*pmd)) {
		ctx->last_addr = end;
		return 0;
	}
#endif
	if (pmd_devmap(*pmd)) {
		ctx->last_addr = end;
		return 0;
	}
	if (end <= addr) {
		ctx->last_addr = end;
		return 0;
	}

	/* isolate_lru_page() takes only zone->lru_lock spinlock (no sleep, no IO).
	 * Exact same pattern as native MADV_PAGEOUT (mm/madvise.c). */
	pte = pte_offset_map_lock(mm, pmd, addr, &ptl);
	orig_pte = pte;
	for (; addr < end; pte++, addr += PAGE_SIZE) {
		pte_t ptent = READ_ONCE(*pte);
		struct page *page;
		bool young;

		if (ctx->try_budget == 0 || ctx->nr >= PAMS_S4_ISO_CHUNK)
			break;
		if (!pte_present(ptent))
			continue;
		page = vm_normal_page(vma, addr, ptent);
		if (!page || PageCompound(page))
			continue;
		if (!PageAnon(page) || !PageSwapBacked(page) || PageSwapCache(page) ||
		    !PageLRU(page) || PageUnevictable(page) || PageMlocked(page) ||
		    PageWriteback(page) || page_mapcount(page) != 1)
			continue;

		/*
		 * Coldness check that cannot be faked by a single round.
		 *
		 * Step 1: read the Accessed/Young bit BEFORE clearing it. If the
		 * page has been touched since our last scan, restart this chunk's
		 * cold clock and skip the page entirely this round.
		 * Step 2: only when the chunk's clock has been running for at
		 * least cold_min_ms may the page enter the reclaim list; this
		 * forces at least two separate scan rounds with no access in
		 * between, so a page is never swapped out the same round its
		 * young bit got cleared.
		 * Step 3: first time we ever look at this chunk: start its clock
		 * and skip (a fresh process must never be treated as cold on the
		 * first pass).
		 */
		young = pte_young(ptent) || PageReferenced(page);
		if (young) {
			/*
			 * The page was accessed since our last scan: refresh this
			 * chunk's cold clock and skip the page this round.
			 *
			 * CRITICAL: also CLEAR the accessed bit. If we only
			 * recorded the timestamp and left the young bit set, the
			 * next scan would see young=1 again, refresh the clock
			 * again, and the page would never become eligible: the
			 * cold clock could never expire. Clearing the bit is what
			 * makes the clock progress.
			 *
			 * SAFETY: ptep_test_and_clear_young() only clears the
			 * Access Flag via cmpxchg to pte_mkold; the mapping stays
			 * 100% intact (never ptep_get_and_clear / ptep_clear_flush
			 * / set_pte_at).
			 */
			ptep_test_and_clear_young(vma, addr, pte);
			ClearPageReferenced(page);
			pams_chunk_touch(ctx->pp, addr, ctx->now_ms);
			ctx->refreshed++;
			ctx->cold_skips++;
			continue;
		}
		if (!pams_chunk_is_cold(ctx->pp, addr, ctx->now_ms, ctx->cold_min_ms)) {
			/* First observation (or clock restarted): start it now. */
			pams_chunk_ensure(ctx->pp, addr, ctx->now_ms);
			ctx->cold_skips++;
			continue;
		}

		/* Match native MADV_PAGEOUT (mm/madvise.c): clear reference/young before
		 * isolating so cold pages are not immediately re-activated by
		 * page_check_references() on historical stale AF=1 bits.
		 * SAFETY: uses ONLY ptep_test_and_clear_young() (cmpxchg to pte_mkold
		 * clearing Access Flag bit; mapping PTE remains 100% intact) — never
		 * ptep_clear_flush / ptep_get_and_clear / set_pte_at. */
		ptep_test_and_clear_young(vma, addr, pte);
		ClearPageReferenced(page);
		test_and_clear_page_young(page);
		if (!isolate_lru_page(page)) {
			list_add_tail(&page->lru, &ctx->list);
			ctx->nr++;
			ctx->try_budget--;
		}
	}
	ctx->last_addr = addr;
	pte_unmap_unlock(orig_pte, ptl);
	return (ctx->try_budget == 0 || ctx->nr >= PAMS_S4_ISO_CHUNK) ? -EAGAIN : 0;
}

static const struct mm_walk_ops pams_s4_collect_ops = {
	.pmd_entry = pams_s4_collect_pmd,
	.pte_hole = pams_s4_hole,
};

/* S4 zram-full pipeline helper: instead of stalling permanently when zram physical
 * RAM hits the cap, trigger budgeted S5 writeback (mark FRIGID pages IDLE + write
 * to flash backing) to free zram RAM, then allow S4 to continue.
 * Never called while holding mmap_sem or ptl. */
static void pams_s4_set_backoff(void)
{
	u64 now = pams_now_ms();
	u64 period = (u64)atomic_read(&pams_cfg.sample_period_ms);
	u64 span = max_t(u64, period, 5000UL);

	atomic_long_set(&pams_s4_backoff_until_ms, (long)(now + span));
}

static bool pams_s4_in_backoff(void)
{
	u64 until = (u64)atomic_long_read(&pams_s4_backoff_until_ms);
	u64 now = pams_now_ms();

	if (!until || now >= until)
		return false;
	PAMS_INC(s4_backoff_skips);
	return true;
}

/*
 * Zram-full relief policy (v7.2):
 * - Never call writeback with force=true. Writeback to flash is ONLY allowed
 *   when: total enabled=1 AND auto_writeback_enable=1 AND PAMS_MODE_FULL
 *   (zram + backing present and S5 enabled in mode table).
 * - When relief cannot write flash (auto_writeback_enable=0, pure zram without
 *   backing, LEGACY_SWAP, etc.), set a period-level backoff so S4 does NOT retry
 *   zram-capacity relief on every process and every pass (eliminates global
 *   retry storm). S4 resumes automatically once the backoff expires or memory
 *   falls back below zram_mem_max_pct.
 */
static bool pams_zram_try_relieve_pressure(struct mm_struct *mm, struct pams_proc *pp)
{
	enum pams_mode mode = pams_get_mode();

	if (!pams_has_cap(PAMS_CAP_ZRAM))
		return true;	/* not a zram pool; cap does not apply */
	if (pams_zram_mem_below_cap())
		return true;

	PAMS_INC(zram_over_limit_events);

	/* Can flash writeback relieve zram right now? */
	if (!atomic_read(&pams_cfg.enabled) ||
	    !atomic_read(&pams_cfg.auto_writeback_enable) ||
	    mode != PAMS_MODE_FULL || !pams_has_cap(PAMS_CAP_BACKING) ||
	    !(pams_s45_tbl[mode] & 0x2U) || !mm || !pp) {
		pams_s4_set_backoff();
		PAMS_INC(zram_relief_fail);
		PAMS_INC(s4_capacity_fail);
		return false;
	}

	/* Respect process wake holdoff even when under zram cap pressure. */
	{
		u64 w_ms = (u64)atomic_read(&pams_cfg.wake_holdoff_ms);
		u32 tgid = READ_ONCE(pp->tgid);

		if (tgid && pams_proc_in_holdoff(pp, tgid, w_ms, pams_now_ms())) {
			PAMS_INC(s6_holdoff_skips);
			pams_s4_set_backoff();
			return false;
		}
	}

	{
		unsigned long wb_budget = (unsigned long)atomic_read(&pams_cfg.wb_global_budget);
		unsigned long before = pams_zram_get_swap_mem_used_bytes();
		unsigned long after;

		if (wb_budget < 4096UL)
			wb_budget = 4096UL;
		/* force=false: respects auto_writeback_enable and S6 holdoff. */
		pams_s5_mark_for_mm(mm, pp, wb_budget, false);
		after = pams_zram_get_swap_mem_used_bytes();
		if (pams_zram_mem_below_cap() || after < before) {
			PAMS_INC(zram_relief_success);
			return true;
		}
	}

	pams_s4_set_backoff();
	PAMS_INC(zram_relief_fail);
	PAMS_INC(s4_capacity_fail);
	return false;
}

static unsigned long pams_s4_swapout_mm(struct mm_struct *mm, struct pams_proc *pp,
					unsigned long proc_budget, bool force, bool target_frozen)
{
	unsigned long min_rss_pages;
	unsigned long budget_left, total_budget_granted;
	unsigned long total_reclaimed = 0;
	enum pams_mode mode = pams_get_mode();
	unsigned int passes = 0;
	unsigned int empty_passes = 0;
	unsigned long scan_span;

	/* Hardware capability & mode table are hard boundaries for S4. */
	if (!pams_has_cap(PAMS_CAP_SWAP) || get_nr_swap_pages() <= 0)
		return 0;
	if (!(pams_s45_tbl[mode] & 0x1U))
		return 0;
	if (!force && pams_s4_in_backoff())
		return 0;

	min_rss_pages = (unsigned long)atomic_read(&pams_cfg.rss_min_mb) * (1024UL * 1024UL / PAGE_SIZE);
	if (!force && get_mm_rss(mm) < min_rss_pages)
		return 0;
	if (!pams_s7_gate_pass(force))
		return 0;

	if (pams_has_cap(PAMS_CAP_ZRAM) && !pams_zram_mem_below_cap()) {
		PAMS_INC(zram_over_limit_events);
		/* Full pipeline: zram full -> trigger S5 writeback to flash -> resume S4 */
		if (pams_has_cap(PAMS_CAP_BACKING) &&
		    (pams_s45_tbl[pams_get_mode() & 3U] & 0x2) && mm && pp) {
			if (!pams_zram_try_relieve_pressure(mm, pp)) {
				PAMS_INC(s4_capacity_fail);
				return 0;
			}
		} else {
			PAMS_INC(s4_capacity_fail);
			return 0;
		}
	}

	if (!force)
		proc_budget = min_t(unsigned long, proc_budget,
				    (unsigned long)atomic_read(&pams_cfg.swapout_proc_budget));
	else
		proc_budget = min_t(unsigned long, proc_budget, 2048UL);

	budget_left = force ? proc_budget :
		pams_budget_consume(&pams_s4_global_budget, proc_budget);
	if (!budget_left)
		return 0;
	total_budget_granted = budget_left;

	while (budget_left > 0 && passes++ < 32) {
		struct pams_s4_iso_ctx ctx;
		unsigned long start, end, cursor;
		unsigned int inner = 0;
		unsigned long reclaimed_now;
		unsigned long prev_cursor;


		if (!force && pp) {
			u32 tgid = READ_ONCE(pp->tgid);
			u64 w_ms = (u64)atomic_read(&pams_cfg.wake_holdoff_ms);
			if (pams_proc_in_holdoff(pp, tgid, w_ms, pams_now_ms())) {
				PAMS_INC(s6_holdoff_skips);
				break;
			}
			/* If target was frozen at job start and has now thawed/woken, stop
			 * immediately so running foreground/background work isn't paged out. */
			if (target_frozen) {
				struct task_struct *tsk_chk = pams_get_leader_by_tgid(tgid);
				bool still_frozen = tsk_chk ? pams_task_fully_frozen(tsk_chk) : false;
				if (tsk_chk)
					put_task_struct(tsk_chk);
				if (!still_frozen)
					break;
			}
		}
		if (get_nr_swap_pages() <= 0)
			break;
		if (pams_has_cap(PAMS_CAP_ZRAM) && !pams_zram_mem_below_cap()) {
			if (!(pams_has_cap(PAMS_CAP_BACKING) && (pams_s45_tbl[mode & 3U] & 0x2)) ||
			    !pams_zram_try_relieve_pressure(mm, pp))
				break;
		}

		INIT_LIST_HEAD(&ctx.list);
		ctx.nr = 0;
		ctx.try_budget = min_t(unsigned long, budget_left,
				min_t(unsigned long,
				      max_t(unsigned long, (unsigned long)atomic_read(&pams_cfg.batch_pages), 16UL),
				      (unsigned long)PAMS_S4_ISO_CHUNK));
		ctx.last_addr = 0;
		ctx.chunk_end = 0;
		ctx.pp = pp;
		ctx.now_ms = pams_now_ms();
		ctx.cold_min_ms = (u64)atomic_read(&pams_cfg.cold_min_ms);
		ctx.cold_skips = 0;
		ctx.refreshed = 0;

		if (!down_read_trylock(&mm->mmap_sem)) {
			msleep(20);
			continue;
		}
		end = min_t(unsigned long, mm->highest_vm_end, TASK_SIZE);
		start = pp ? READ_ONCE(pp->s4_cursor) : 0;
		if (!end || start >= end)
			start = 0;
		cursor = start;
		prev_cursor = start;

		while (cursor < end && ctx.nr < ctx.try_budget && inner++ < 64) {
			struct vm_area_struct *vma = find_vma(mm, cursor);
			unsigned long vma_end, sub;

			if (!vma) {
				/* No more VMAs: whole range after cursor was covered */
				cursor = end;
				break;
			}
			if (cursor < vma->vm_start)
				cursor = vma->vm_start;
			if (cursor >= end)
				break;
			vma_end = min_t(unsigned long, end, vma->vm_end);
			if (!vma_is_anonymous(vma) || !can_madv_lru_vma(vma) ||
			    (vma->vm_flags & (VM_IO | VM_PFNMAP | VM_HUGETLB | VM_MIXEDMAP | VM_LOCKED | VM_SPECIAL))) {
				cursor = vma_end;
				continue;
			}
			sub = cursor;
			while (sub < vma_end && ctx.nr < ctx.try_budget) {
				unsigned long chunk_end = min_t(unsigned long, vma_end, sub + 128UL * PAGE_SIZE);

				ctx.chunk_end = chunk_end;
				ctx.last_addr = sub;
				walk_page_range(mm, sub, chunk_end, &pams_s4_collect_ops, &ctx);
				/*
				 * Advance by where the walker ACTUALLY stopped
				 * (ctx.last_addr), not blindly to chunk_end: if
				 * the batch budget filled partway through the
				 * chunk we must resume right there, never skip
				 * the unscanned tail.
				 */
				if (ctx.last_addr <= sub)
					sub = min_t(unsigned long, vma_end, sub + PAGE_SIZE);
				else
					sub = min_t(unsigned long, chunk_end, ctx.last_addr);
				if (ctx.nr >= ctx.try_budget) {
					/* Budget full: resume from sub (the exact stop point). */
					cursor = sub;
					goto scan_done;
				}
			}
			cursor = vma_end;
		}
scan_done:
		if (pp) {
			/* If nothing was scanned at all, wrap so we never stick. */
			unsigned long next_cur = (cursor <= start && inner > 1) ? 0UL : cursor;

			if (next_cur >= end)
				next_cur = 0UL;
			WRITE_ONCE(pp->s4_cursor, next_cur);
			scan_span = (next_cur > start) ? (next_cur - start) :
				    (end - start + next_cur);
		} else {
			scan_span = cursor > prev_cursor ? (cursor - prev_cursor) : 0UL;
		}
		up_read(&mm->mmap_sem);		/* RELEASE mmap_sem BEFORE ANY IO! */

		PAMS_ADD(s4_cold_time_skip, ctx.cold_skips);
		if (ctx.cold_skips || ctx.refreshed)
			PAMS_INC(s4_cursor_moved);

		/*
		 * No candidate this pass: NEVER break out of the whole S4 run.
		 * The cursor has already been advanced past the scanned region, so
		 * simply continue with the next pass to cover the rest of the
		 * address space (a chunk full of young pages must not stop the
		 * scan from ever reaching the cold region behind it).
		 */
		if (ctx.nr == 0) {
			/*
			 * Nothing eligible this pass. The cursor was advanced by
			 * the scan, so if we scanned a full window without finding
			 * a candidate there is no point burning the whole budget in
			 * this round; keep going a bounded number of passes so a
			 * process whose cold pages live behind a young-heavy region
			 * still gets covered, then stop instead of spinning.
			 */
			if (++empty_passes >= 4 || scan_span == 0)
				break;
			cond_resched();
			continue;
		}
		empty_passes = 0;

		/* Outside mmap_sem: native reclaim_pages() (MADV_PAGEOUT mechanism). */
		reclaimed_now = reclaim_pages(&ctx.list);
		INIT_LIST_HEAD(&ctx.list);
		if (reclaimed_now < ctx.nr)
			PAMS_ADD(s4_kept_ref_pages, (ctx.nr - reclaimed_now));
		budget_left -= ctx.nr;
		total_reclaimed += reclaimed_now;
		PAMS_ADD(swapped_out_pages, reclaimed_now);
		cond_resched();
	}

	if (total_budget_granted > total_reclaimed && !force)
		atomic_long_add((long)(total_budget_granted - total_reclaimed), &pams_s4_global_budget);
	return total_reclaimed;
}

/* =========================================================================
 * S5: FRIGID-only ZRAM_IDLE marking + budgeted writeback with delegation.
 * Uses native pagewalk (bounds guaranteed by walk_page_range + explicit
 * pmd_addr_end clamping) - never hand-walks pgd/pud/pmd across boundaries.
 * Writeback only touches slots we just marked IDLE and that remain IDLE.
 * F13 clustering is performed inside pams_zram_writeback_entries().
 * ========================================================================= */
struct pams_s5_out {
	unsigned long offsets[PAMS_S5_BATCH];
	unsigned int nr;
	unsigned int type;
	unsigned long last_addr;
	unsigned long chunk_end;
};

static int pams_s5_hole(unsigned long addr, unsigned long end, struct mm_walk *walk)
{
	struct pams_s5_out *out = walk->private;

	(void)addr;
	out->last_addr = min_t(unsigned long, end, out->chunk_end);
	return 0;
}

static int pams_s5_pmd_entry(pmd_t *pmd, unsigned long addr, unsigned long end,
			     struct mm_walk *walk)
{
	struct pams_s5_out *out = walk->private;
	struct mm_struct *mm = walk->mm;
	struct vm_area_struct *vma = walk->vma;
	pte_t *pte, *orig_pte;
	spinlock_t *ptl;

	end = min_t(unsigned long, end, min(pmd_addr_end(addr, end), out->chunk_end));
	if (out->nr >= PAMS_S5_BATCH) {
		out->last_addr = addr;
		return -EAGAIN;
	}
	if (!vma || !vma_is_anonymous(vma) || !can_madv_lru_vma(vma) ||
	    (vma->vm_flags & (VM_IO | VM_PFNMAP | VM_HUGETLB | VM_MIXEDMAP | VM_LOCKED | VM_SPECIAL))) {
		out->last_addr = end;
		return 0;
	}
	if (pmd_none(*pmd) || pmd_trans_unstable(pmd)) {
		out->last_addr = end;
		return 0;
	}
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
	if (pmd_trans_huge(*pmd)) {
		out->last_addr = end;
		return 0;
	}
#endif
	if (pmd_devmap(*pmd)) {
		out->last_addr = end;
		return 0;
	}
	if (end <= addr) {
		out->last_addr = end;
		return 0;
	}

	pte = pte_offset_map_lock(mm, pmd, addr, &ptl);
	orig_pte = pte;
	for (; addr < end && out->nr < PAMS_S5_BATCH; pte++, addr += PAGE_SIZE) {
		pte_t ptent = READ_ONCE(*pte);
		swp_entry_t entry;

		if (!is_swap_pte(ptent))
			continue;
		entry = pte_to_swp_entry(ptent);
		if (non_swap_entry(entry) || !entry.val || swp_offset(entry) == 0)
			continue;
		if (out->nr == 0)
			out->type = swp_type(entry);
		if (swp_type(entry) != out->type)
			continue;
		out->offsets[out->nr++] = swp_offset(entry);
	}
	pte_unmap_unlock(orig_pte, ptl);
	out->last_addr = addr;
	return (out->nr >= PAMS_S5_BATCH) ? -EAGAIN : 0;
}

static const struct mm_walk_ops pams_s5_walk_ops = {
	.pmd_entry = pams_s5_pmd_entry,
	.pte_hole = pams_s5_hole,
};
/* Collect at most `max_offsets` swap offsets of the FIRST seen swap type from
 * [start_addr, end_addr). Pure PTE scan under caller's mmap_sem lock.
 * Cursor strictly advances to >= vma_end on every outer iteration (never loops
 * on the same VMA when types differ). */
static unsigned long pams_s5_collect_offsets(struct mm_struct *mm,
					     unsigned long start_addr, unsigned long end_addr,
					     unsigned int max_offsets,
					     unsigned int *type_out,
					     unsigned long *offsets_out,
					     unsigned long *next_out)
{
	unsigned long cursor = start_addr;
	unsigned int nr = 0, type = 0;
	bool type_set = false;

	while (cursor < end_addr && nr < max_offsets) {
		struct vm_area_struct *vma = find_vma(mm, cursor);
		unsigned long vma_end, addr;
		bool full = false;

		if (!vma || vma->vm_start >= end_addr) {
			cursor = end_addr;
			break;
		}
		if (cursor < vma->vm_start)
			cursor = vma->vm_start;
		if (cursor >= end_addr) {
			cursor = end_addr;
			break;
		}
		vma_end = min_t(unsigned long, end_addr, vma->vm_end);
		if (!vma_is_anonymous(vma) || !can_madv_lru_vma(vma) ||
		    (vma->vm_flags & (VM_IO | VM_PFNMAP | VM_HUGETLB | VM_MIXEDMAP | VM_LOCKED | VM_SPECIAL))) {
			cursor = vma_end;
			continue;
		}

		addr = cursor;
		while (addr < vma_end && nr < max_offsets) {
			unsigned long chunk_end = min_t(unsigned long, vma_end, addr + 64UL * PAGE_SIZE);
			struct pams_s5_out out;
			unsigned int k, j, m;

			memset(&out, 0, sizeof(out));
			out.chunk_end = chunk_end;
			out.last_addr = addr;
			walk_page_range(mm, addr, chunk_end, &pams_s5_walk_ops, &out);

			/* Compact offsets of the single selected swap type without overflow. */
			m = min_t(unsigned int, out.nr, max_offsets - nr);
			for (k = 0, j = 0; j < out.nr && k < m; j++) {
				if (!type_set) {
					type = out.type;
					type_set = true;
				}
				if (out.type == type)
					offsets_out[nr + (k++)] = out.offsets[j];
			}
			nr += k;

			if (out.last_addr > addr)
				addr = min_t(unsigned long, chunk_end, out.last_addr);
			else
				addr = min_t(unsigned long, chunk_end, addr + PAGE_SIZE);

			if (addr < vma_end && (out.nr >= PAMS_S5_BATCH || nr >= max_offsets)) {
				full = true;
				cursor = addr;
				break;
			}
		}
		if (full)
			break;
		cursor = vma_end;
	}

	*type_out = type;
	*next_out = (cursor >= end_addr) ? end_addr : cursor;
	return nr;
}

/* Cooldown FIFO helpers (single consumer/producer: pams-sd context only,
 * also safe if called from manual S5 paths because only S5 auto path uses it). */
static unsigned int pams_cool_q_count(void)
{
	return (pams_cool_q_head - pams_cool_q_tail) & PAMS_COOL_Q_MASK;
}

static bool pams_cool_q_push(unsigned long offset, u64 now_ms)
{
	unsigned int next = (pams_cool_q_head + 1U) & PAMS_COOL_Q_MASK;

	if (next == pams_cool_q_tail)
		return false;	/* queue full -> natural backpressure */
	pams_cool_q[pams_cool_q_head].offset = offset;
	pams_cool_q[pams_cool_q_head].mark_ms = now_ms;
	pams_cool_q_head = next;
	return true;
}

static bool pams_cool_q_head_ready(u64 now_ms)
{
	u64 cool_ms = (u64)atomic_read(&pams_cfg.auto_wb_cool_ms);
	u64 mark;

	if (pams_cool_q_count() == 0)
		return false;
	mark = pams_cool_q[pams_cool_q_tail].mark_ms;
	if (now_ms < mark)
		return true;	/* clock anomaly -> let flush re-check safely */
	return (now_ms - mark) >= cool_ms;
}

/*
 * Flush up to `budget` cooled entries from the FIFO via merged-bio writeback.
 * Only pops entries whose age >= auto_wb_cool_ms; stops at the first un-cooled
 * entry (FIFO ordering). pams_zram_writeback_entries verifies ZRAM_IDLE at
 * commit time so slots accessed during cooldown are skipped safely.
 */
static unsigned long pams_auto_wb_flush_cooled(unsigned long budget)
{
	unsigned long offs[32], stamp[32];
	unsigned int n = 0, k;
	unsigned long written_total = 0;
	u64 now_ms = pams_now_ms();
	u64 cool_ms = (u64)atomic_read(&pams_cfg.auto_wb_cool_ms);
	int type = pams_zram_active_swap_type();

	if (type < 0)
		return 0;

	while (written_total < budget && n < ARRAY_SIZE(offs) &&
	       pams_cool_q_count() > 0) {
		struct pams_cool_ent e = pams_cool_q[pams_cool_q_tail];

		if (now_ms < e.mark_ms || (now_ms - e.mark_ms) < cool_ms)
			break;	/* head not cooled yet */

		pams_cool_q_tail = (pams_cool_q_tail + 1U) & PAMS_COOL_Q_MASK;
		offs[n] = e.offset;
		stamp[n] = e.mark_ms;
		n++;

		if (n == ARRAY_SIZE(offs)) {
			unsigned long w = 0;
			bool lim = false;
			int ret;

			ret = pams_zram_writeback_entries((unsigned int)type, offs, n, &w, &lim);
			written_total += w;
			if (w) {
				PAMS_ADD(written_back_pages, w);
				PAMS_ADD(auto_wb_pages, w);
			}
			if (ret || lim) {
				/* Requeue all popped entries (already-written ones are
				 * ZRAM_WB and will be skipped safely next round). */
				for (k = 0; k < n; k++)
					pams_cool_q_push(offs[k], stamp[k]);
				return written_total;
			}
			n = 0;
			cond_resched();
		}
	}
	if (n) {
		unsigned long w = 0;
		bool lim = false;
		int ret = pams_zram_writeback_entries((unsigned int)type, offs, n, &w, &lim);

		written_total += w;
		if (w) {
			PAMS_ADD(written_back_pages, w);
			PAMS_ADD(auto_wb_pages, w);
		}
		if (ret || lim) {
			for (k = 0; k < n; k++)
				pams_cool_q_push(offs[k], stamp[k]);
		}
	}
	return written_total;
}

/*
 * S5 policy (v7.2):
 *   - FRIGID-only candidates (when called from scheduler) get marked IDLE.
 *   - IDLE marking requires PAMS_MODE_FULL (zram swap active AND backing bound),
 *     enabled=1, mode S5 bit set, and never runs in pure zram (no backing) or
 *     pure swap (LEGACY_SWAP) or NONE modes -> zero wasted PTE scans.
 *   - Flash writeback inside S5 happens ONLY when auto_writeback_enable=1
 *     (never bypassed by force/manual flags from internal paths), and only
 *     for slots that have cooled in the cooldown FIFO for auto_wb_cool_ms.
 */
static int pams_s5_mark_for_mm(struct mm_struct *mm, struct pams_proc *pp,
			       unsigned long budget, bool force)
{
	unsigned long marked_total = 0, cooled_written = 0;
	unsigned int passes = 0;
	u32 tgid = pp ? READ_ONCE(pp->tgid) : 0;
	enum pams_mode mode = pams_get_mode();
	bool allow_mark, allow_wb;

	if (!budget || atomic_read(&pams_stopping))
		return 0;

	allow_mark = atomic_read(&pams_cfg.enabled) &&
		     pams_has_cap(PAMS_CAP_ZRAM) && pams_has_cap(PAMS_CAP_BACKING) &&
		     mode == PAMS_MODE_FULL && (pams_s45_tbl[mode] & 0x2U);
	allow_wb = allow_mark && atomic_read(&pams_cfg.auto_writeback_enable);

	/* Step 1: write out already-cooled IDLE slots (if auto wb enabled and S7 gate passes). */
	if (allow_wb && (force || pams_s7_gate_pass(false)))
		cooled_written = pams_auto_wb_flush_cooled(min_t(unsigned long, budget, 1024UL));

	/* Step 2: mark new cold candidates IDLE (only when PAMS itself can later
	 * write them to backing; never mark IDLE in pure zram without backing). */
	if (!allow_mark) {
		PAMS_INC(s5_skipped_no_backing);
		return (int)cooled_written;
	}
	if (!force && !pams_s7_gate_pass(false))
		return (int)cooled_written;

	/* Respect S6 wake holdoff and process budget per pass. */
	if (!force && tgid && pams_proc_in_holdoff(pp, tgid, (u64)atomic_read(&pams_cfg.wake_holdoff_ms), pams_now_ms())) {
		PAMS_INC(s6_holdoff_skips);
		return (int)cooled_written;
	}

	/* Bounded single-pass candidate collection per mm per invocation
	 * (no 16-pass × 4KB re-scan storm). */
	{
		unsigned long *offsets_buf;
		unsigned long nr_slots = 2UL * PAMS_S5_BATCH;

		offsets_buf = kmalloc_array(nr_slots, sizeof(unsigned long), GFP_KERNEL);
		if (!offsets_buf)
			return (int)cooled_written;

		while (marked_total < budget && passes++ < 2) {
			unsigned int max_batch = (unsigned int)min_t(unsigned long, nr_slots, budget - marked_total);
			unsigned long next_cursor = 0, cursor, end;
			unsigned int type = 0, m = 0, k, pushed = 0;
			unsigned long nr;

			cursor = pp ? READ_ONCE(pp->s5_cursor) : 0UL;
			if (!down_read_trylock(&mm->mmap_sem)) {
				if (passes >= 2)
					break;
				continue;
			}
			end = min_t(unsigned long, mm->highest_vm_end, TASK_SIZE);
			if (!end || cursor >= end)
				cursor = 0;
			nr = pams_s5_collect_offsets(mm, cursor, end, max_batch,
						     &type, offsets_buf, &next_cursor);
			if (pp)
				WRITE_ONCE(pp->s5_cursor, (next_cursor >= end) ? 0UL : next_cursor);
			up_read(&mm->mmap_sem);

			if (!nr)
				break;

			/* Re-check S6 holdoff after scan. */
			if (!force && tgid && pams_proc_in_holdoff(pp, tgid, (u64)atomic_read(&pams_cfg.wake_holdoff_ms), pams_now_ms())) {
				PAMS_INC(s6_holdoff_skips);
				break;
			}

			if (allow_wb) {
				u64 now_ms = pams_now_ms();

				/*
				 * Save original candidate offsets: pams_zram_mark_entries_idle
				 * compacts offsets[] in place to the newly-marked ones.
				 * To enqueue ALL eligible candidates (both newly-IDLE and
				 * already-IDLE that are not yet in the queue), copy first.
				 */
				{
					unsigned long orig[32];
					unsigned int copy_n = min_t(unsigned int, nr, 32U);

					for (k = 0; k < copy_n; k++)
						orig[k] = offsets_buf[k];

					if (pams_zram_mark_entries_idle(type, offsets_buf, (unsigned int)nr, &m) == 0) {
						marked_total += m;
						PAMS_ADD(marked_idle_pages, m);
					}
					/*
					 * Enqueue every candidate offset into the cooldown FIFO.
					 * Newly-marked ones start cooling now; already-IDLE ones also
					 * enter cooling (if they were accessed meanwhile, ZRAM_IDLE is
					 * cleared and writeback skips them; duplicates in queue are
					 * harmless because popped non-IDLE/WB slots are skipped).
					 */
					for (k = 0; k < copy_n; k++) {
						if (!pams_cool_q_push(orig[k], now_ms)) {
							PAMS_INC(s5_idle_only_skips);
							break;	/* queue full -> backpressure */
						}
						pushed++;
					}
					(void)pushed;
				}
			} else {
				PAMS_INC(s5_idle_only_skips);
				break;	/* auto_writeback_enable=0: do not mark IDLE repeatedly */
			}
			cond_resched();
		}
		kfree(offsets_buf);
	}

	return (int)(marked_total + cooled_written);
}


/* =========================================================================
 * S execution engine (single dedicated kthread: pams-sd)
 * ========================================================================= */
static void pams_exec_s_jobs(struct pams_proc *pp, u32 jobs, bool force)
{
	struct mm_struct *mm;
	u32 s8 = 0, grade;
	unsigned long rss, min_rss_pages;
	enum pams_mode mode;

	/*
	 * enabled is a HARD boundary for all automatic work AND for internal
	 * relief paths (never bypassed by internal force). Only manual S4/S3
	 * pageout can run when enabled==0? Per spec 3.2: "enabled=0 总开关:
	 * 内部自动任务（含腾位写盘）必须尊重总开关；手动 sysfs 触发仍可工作，
	 * 但绝不自动写闪存". So manual pageout (force=true from force_swapout_pid)
	 * is allowed to run S3/S4, while S5 is disabled below unless auto_writeback_enable
	 * and enabled are both 1.
	 */
	if ((!atomic_read(&pams_cfg.enabled) && !force) || atomic_read(&pams_stopping))
		return;
	if (pams_in_boot_grace(pams_now_ms()))
		return;

	mm = pams_pin_mm_for_proc(pp, &s8);
	if (!mm)
		return;

	mode = pams_get_mode();
	grade = READ_ONCE(pp->grade);
	rss = get_mm_rss(mm);
	min_rss_pages = (unsigned long)atomic_read(&pams_cfg.rss_min_mb) * (1024UL * 1024UL / PAGE_SIZE);

	/* S8 safety boundary (ALWAYS enforced, even for root force test). */
	if (s8 & (BIT(0) | BIT(1))) {
		PAMS_INC(s8_rejected);
		jobs &= ~(PAMS_SJOB_S3 | PAMS_SJOB_S4 | PAMS_SJOB_S5);
	}
	if (!force && !(pams_s8_lookup(s8) & 0x1)) {
		PAMS_INC(s8_rejected);
		jobs &= ~(PAMS_SJOB_S4 | PAMS_SJOB_S5);
	}

	/* Hardware/mode-table gates: NEVER bypassed by force.
	 * - S4 requires swap present and mode S4 bit set (LEGACY_SWAP bit now 1).
	 * - S5 requires zram+backing FULL mode and S5 mode bit set (never in
	 *   LEGACY_SWAP / ZRAM_ONLY / NONE even with force=true). */
	if (!(pams_s45_tbl[mode] & 0x1U) || !pams_has_cap(PAMS_CAP_SWAP))
		jobs &= ~PAMS_SJOB_S4;
	if (!(pams_s45_tbl[mode] & 0x2U) || mode != PAMS_MODE_FULL ||
	    !pams_has_cap(PAMS_CAP_ZRAM) || !pams_has_cap(PAMS_CAP_BACKING))
		jobs &= ~PAMS_SJOB_S5;

	if ((jobs & PAMS_SJOB_S3) && (force || grade >= PAMS_GRADE_COLD) && !(s8 & (BIT(0) | BIT(1)))) {
		unsigned long s3_budget = max_t(unsigned long,
						(unsigned long)atomic_read(&pams_cfg.batch_pages) * 16UL, 2048UL);

		pams_s3_demote_mm(mm, pp, s3_budget, force);
	}

	if ((jobs & PAMS_SJOB_S4) && (force || grade >= PAMS_GRADE_COLD ||
					pams_s7_gate_pass(false))) {
		if (!force && (s8 & BIT(2)) && !atomic_read(&pams_cfg.swap_frozen_enabled)) {
			/* Respect explicit user disable via sysfs swap_frozen_enabled */
		} else if (force || (rss >= min_rss_pages && get_nr_swap_pages() > 0))
			pams_s4_swapout_mm(mm, pp, atomic_read(&pams_cfg.swapout_proc_budget), force,
					   (s8 & BIT(2)) != 0);
	}

	/* S5 auto path never runs when auto_writeback_enable=0 (no IDLE marking
	 * churn, no flash writes) and never runs during manual S3+S4 triggers. */
	if ((jobs & PAMS_SJOB_S5) && !force && grade >= PAMS_GRADE_COLD) {
		if (atomic_read(&pams_cfg.enabled) && atomic_read(&pams_cfg.auto_writeback_enable))
			pams_s5_mark_for_mm(mm, pp, (unsigned long)atomic_read(&pams_cfg.wb_global_budget), false);
	}

	mmput(mm);
}

static int pams_s_main(void *data)
{
	while (!kthread_should_stop() && !atomic_read(&pams_stopping)) {
		struct pams_s_req req;
		struct pams_proc *pp = NULL;
		unsigned long flags;
		bool have = false;

		spin_lock_irqsave(&pams_s_ring_lock, flags);
		if (pams_s_ring_tail != pams_s_ring_head) {
			req = pams_s_ring[pams_s_ring_tail];
			pams_s_ring_tail = (pams_s_ring_tail + 1) & PAMS_S_RING_MASK;
			have = true;
		}
		spin_unlock_irqrestore(&pams_s_ring_lock, flags);

		if (!have) {
			wait_event_interruptible_timeout(pams_s_wait,
							 pams_s_ring_tail != pams_s_ring_head ||
							 kthread_should_stop() || atomic_read(&pams_stopping),
							 msecs_to_jiffies(2000));
			if (atomic_read(&pams_cfg.enabled) &&
			    atomic_read(&pams_cfg.auto_writeback_enable) &&
			    pams_get_mode() == PAMS_MODE_FULL &&
			    pams_cool_q_head_ready(pams_now_ms()) &&
			    pams_s7_gate_pass(false))
				pams_auto_wb_flush_cooled((unsigned long)atomic_read(&pams_cfg.wb_global_budget));
			continue;
		}

		/*
		 * Drain any cooled IDLE slots even when no process S-job is queued,
		 * provided auto writeback is enabled and the S7 memory gate passes.
		 * This is O(1) when the cooldown queue is empty or its head has not
		 * reached auto_wb_cool_ms yet, so idle pams-sd keeps sleeping.
		 */
		if (atomic_read(&pams_cfg.enabled) &&
		    atomic_read(&pams_cfg.auto_writeback_enable) &&
		    pams_get_mode() == PAMS_MODE_FULL &&
		    pams_cool_q_head_ready(pams_now_ms()) &&
		    pams_s7_gate_pass(false)) {
			pams_auto_wb_flush_cooled((unsigned long)atomic_read(&pams_cfg.wb_global_budget));
		}

		pp = pams_lookup_proc_mm_ref(req.mm_key);
		if (pp) {
			if (READ_ONCE(pp->tgid) == req.tgid)
				pams_exec_s_jobs(pp, req.jobs, false);
			/*
			 * v7.2: clear s_work_queued bits AFTER execution completes.
			 * Never skip clearing (skipping would permanently wedge
			 * pams_enqueue_s_job's dedup mask for this process).
			 */
			atomic_andnot(req.jobs, &pp->s_work_queued);
			pams_proc_put(pp);
		}
		cond_resched();
	}
	return 0;
}

/* Enqueue S job for a tracked process. Non-sleeping; safe from process context
 * (sampler kthread uses spin_trylock_irqsave for uniformity). */
static bool pams_enqueue_s_job(u32 tgid, unsigned long mm_key, u32 jobs)
{
	struct pams_proc *pp = NULL;
	unsigned long flags;
	unsigned int next;
	bool ok = false;
	bool already = false;
	int old;

	if (!jobs || !mm_key || !tgid || atomic_read(&pams_stopping))
		return false;

	/* Acquire proc reference OUTSIDE the ring spinlock so pams_proc_put never
	 * runs under spin_lock_irqsave (kfree_rcu safety). */
	pp = pams_lookup_proc_mm_ref(mm_key);
	if (!pp)
		return false;

	old = atomic_read(&pp->s_work_queued);
	while ((old & jobs) != jobs) {
		int want = old | jobs;

		if (atomic_cmpxchg(&pp->s_work_queued, old, want) == old)
			break;
		old = atomic_read(&pp->s_work_queued);
	}
	if ((old & jobs) == jobs)
		already = true;

	if (already) {
		pams_proc_put(pp);
		return false;
	}

	spin_lock_irqsave(&pams_s_ring_lock, flags);
	next = (pams_s_ring_head + 1) & PAMS_S_RING_MASK;
	if (next != pams_s_ring_tail) {
		pams_s_ring[pams_s_ring_head].tgid = tgid;
		pams_s_ring[pams_s_ring_head].mm_key = mm_key;
		pams_s_ring[pams_s_ring_head].jobs = jobs;
		pams_s_ring_head = next;
		ok = true;
	}
	spin_unlock_irqrestore(&pams_s_ring_lock, flags);

	if (!ok)
		atomic_andnot(jobs, &pp->s_work_queued);
	pams_proc_put(pp);

	if (ok)
		pams_kick_s_kthread();
	return ok;
}

/* S1 periodic sweep (runs in pamsd kthread context). */
/* S4/S5收益排序：按常驻内存 RSS 从大到小排序（标准选择/插入排序，nr<=512，O(n^2) worst-case
 * 简单起见用效率更高的自底向上归并/快速插入：这里用简单的 Shell sort，小数组稳定 O(n log^2 n)）。 */
static void pams_sort_walk_buf_by_rss_desc(struct pams_proc **arr, unsigned int nr)
{
	static const unsigned int gaps[7] = { 301U, 132U, 57U, 23U, 10U, 4U, 1U };
	unsigned int gi;

	for (gi = 0; gi < 7; gi++) {
		unsigned int gap = gaps[gi];
		unsigned int i;

		for (i = gap; i < nr; i++) {
			struct pams_proc *tmp = arr[i];
			unsigned int j = i;
			unsigned long rtmp = tmp ? READ_ONCE(tmp->rss_pages) : 0;

			while (j >= gap) {
				struct pams_proc *cur = arr[j - gap];
				unsigned long rcur = cur ? READ_ONCE(cur->rss_pages) : 0;

				if (rcur >= rtmp)
					break;
				arr[j] = cur;
				j -= gap;
			}
			arr[j] = tmp;
		}
	}
}

static void pams_s1_sample_all(void)
{
	struct task_struct *task;
	u64 now_ms = pams_now_ms();
	unsigned long h = 0, w = 0, c = 0, f = 0, cold_rss = 0, cold_n = 0;
	unsigned long flags;
	unsigned int nr = 0, i;
	int bkt;

	pams_refresh_caps_now();
	PAMS_INC(samples);

	/* UAF-free task snapshot: pin task_struct references under ONE continuous
	 * rcu_read_lock() (atomic_inc only - never sleeps inside RCU), then drop
	 * rcu_read_lock before calling pams_collect_one_process() (which may
	 * kzalloc/GFP_KERNEL). Never continue next_task() after dropping RCU! */
	{
		unsigned int nt = 0;

		rcu_read_lock();
		for_each_process(task) {
			if (task->tgid != task->pid || (task->flags & (PF_KTHREAD | PF_EXITING)))
				continue;
			if (!pams_scan_tasks || nt >= PAMS_MAX_SCAN_TASKS)
				break;
			get_task_struct(task);
			pams_scan_tasks[nt++] = task;
		}
		rcu_read_unlock();

		for (i = 0; i < nt; i++) {
			task = pams_scan_tasks[i];
			pams_collect_one_process(task, now_ms);
			put_task_struct(task);
			pams_scan_tasks[i] = NULL;
			cond_resched();
		}
	}

	mutex_lock(&pams_walk_mutex);
	spin_lock_irqsave(&pams_proc_lock, flags);
	for (bkt = 0; bkt < PAMS_PROC_HT_SIZE; bkt++) {
		struct pams_proc *pp;

		hlist_for_each_entry(pp, &pams_proc_ht[bkt], node) {
			if (pams_walk_buf && nr < PAMS_MAX_TRACKED) {
				if (refcount_inc_not_zero(&pp->refs))
					pams_walk_buf[nr++] = pp;
			}
		}
	}
	spin_unlock_irqrestore(&pams_proc_lock, flags);

	/* Reap dead entries and compact walk buffer IN PLACE (safe compaction).
	 * Invariant: pams_walk_buf[0 .. live_out-1] contains ONLY non-NULL live entries,
	 * each holding ONE walk_buf reference (released at the end of this function).
	 * Never write NULL over an already-compacted live slot. */
	{
		unsigned int live_out = 0;

		for (i = 0; i < nr; i++) {
			struct pams_proc *pp = pams_walk_buf[i];
			u32 tgid;
			unsigned long mm_key;
			bool alive = false, unlinked = false;
			struct task_struct *tsk = NULL;

			if (!pp)
				continue;
			tgid = READ_ONCE(pp->tgid);
			mm_key = READ_ONCE(pp->mm_key);

			rcu_read_lock();
			tsk = find_task_by_vpid(tgid);
			if (tsk)
				get_task_struct(tsk);
			rcu_read_unlock();

			if (tsk) {
				task_lock(tsk);
				if (!(tsk->flags & PF_EXITING) && tsk->mm &&
				    (unsigned long)tsk->mm == mm_key)
					alive = true;
				task_unlock(tsk);
				put_task_struct(tsk);
			}

			if (!alive) {
				/* Unlink under lock; drop references AFTER unlocking spinlock. */
				spin_lock_irqsave(&pams_proc_lock, flags);
				if (!hlist_unhashed(&pp->node)) {
					hlist_del_init_rcu(&pp->node);
					pams_proc_ht_count--;
					unlinked = true;
				}
				spin_unlock_irqrestore(&pams_proc_lock, flags);
				if (unlinked)
					pams_proc_put(pp);	/* table reference */
				pams_proc_put(pp);		/* walk_buf reference */
				/* Do NOT touch pams_walk_buf[] here: slot may hold live entry. */
				continue;
			}

			if (live_out != i)
				pams_walk_buf[live_out] = pp;
			live_out++;

			switch (READ_ONCE(pp->grade) & 3U) {
			case PAMS_GRADE_HOT:
				h++;
				break;
			case PAMS_GRADE_WARM:
				w++;
				break;
			case PAMS_GRADE_COLD:
				c++;
				cold_rss += READ_ONCE(pp->rss_pages);
				cold_n++;
				break;
			default:
				f++;
				cold_rss += READ_ONCE(pp->rss_pages);
				cold_n++;
				break;
			}
		}

		/* Clear ONLY the unused tail [live_out, old_nr); never touch [0, live_out). */
		for (i = live_out; i < nr; i++)
			pams_walk_buf[i] = NULL;
		nr = live_out;
	}

	spin_lock_irqsave(&pams_proc_lock, flags);
	pams_grade_counts[0] = h;
	pams_grade_counts[1] = w;
	pams_grade_counts[2] = c;
	pams_grade_counts[3] = f;
	WRITE_ONCE(pams_total_cold_rss_pages, cold_rss);
	pams_cold_count = cold_n;
	spin_unlock_irqrestore(&pams_proc_lock, flags);

	atomic_long_set(&pams_s4_global_budget, atomic_read(&pams_cfg.swapout_global_budget));
	atomic_long_set(&pams_s5_global_budget, atomic_read(&pams_cfg.wb_global_budget));

	if (atomic_read(&pams_cfg.enabled) && !atomic_read(&pams_stopping) &&
	    !pams_in_boot_grace(now_ms)) {
		/* S4 spec: prioritize largest-RSS cold processes in the same period so
		 * limited per-process/global budget goes to highest-benefit targets. */
		pams_sort_walk_buf_by_rss_desc(pams_walk_buf, nr);

		for (i = 0; i < nr; i++) {
			struct pams_proc *pp = pams_walk_buf[i];
			u32 g, s8, want_jobs = 0;
			enum pams_mode mode;

			if (!pp)
				continue;
			g = READ_ONCE(pp->grade);
			s8 = READ_ONCE(pp->s8_bits) & 7U;
			mode = pams_get_mode();

			if (s8 & (BIT(0) | BIT(1)))
				continue;
			if (g >= PAMS_GRADE_COLD)
				want_jobs |= PAMS_SJOB_S3;
			/*
			 * Water-mark driven S4 dispatch: when MemAvailable is below
			 * target_avail_mb (or there is a large cold pool), allow S4
			 * to run even for WARM processes. Which individual pages are
			 * actually eligible is still decided per page by the chunk
			 * cold clock (cold_min_ms), so a young/active page is never
			 * swapped out just because its process is only WARM.
			 */
			{
				bool s4_gate = ((g >= PAMS_GRADE_COLD) || pams_s7_gate_pass(false)) &&
					       !pams_s4_in_backoff();

				if (s4_gate && (pams_s45_tbl[mode] & 0x1) &&
				    (!(s8 & BIT(2)) || atomic_read(&pams_cfg.swap_frozen_enabled)))
					want_jobs |= PAMS_SJOB_S4;
			}
			if (g >= PAMS_GRADE_COLD && (pams_s45_tbl[mode] & 0x2) &&
			    mode == PAMS_MODE_FULL && atomic_read(&pams_cfg.auto_writeback_enable))
				want_jobs |= PAMS_SJOB_S5;

			if (!(pams_s8_lookup(s8) & 0x1))
				want_jobs &= ~(PAMS_SJOB_S4 | PAMS_SJOB_S5);

			if ((want_jobs & (PAMS_SJOB_S4 | PAMS_SJOB_S5)) && !(s8 & BIT(2))) {
				u64 holdoff = (u64)atomic_read(&pams_cfg.wake_holdoff_ms);

				if (pams_proc_in_holdoff(pp, READ_ONCE(pp->tgid), holdoff, now_ms)) {
					PAMS_INC(s6_holdoff_skips);
					want_jobs &= PAMS_SJOB_S3;
				}
			}

			if (want_jobs)
				pams_enqueue_s_job(READ_ONCE(pp->tgid), READ_ONCE(pp->mm_key), want_jobs);
		}
	}

	{
		unsigned int n_rel = nr;

		for (i = 0; i < n_rel; i++) {
			struct pams_proc *pp = pams_walk_buf[i];

			if (pp) {
				pams_walk_buf[i] = NULL;	/* clear slot FIRST */
				pams_proc_put(pp);		/* then drop reference */
			}
		}
	}
	mutex_unlock(&pams_walk_mutex);
}

/* =========================================================================
 * F-series: asynchronous prefetch engine (compiled out completely if
 * CONFIG_ZRAM_PAMS_PREFETCH=n, satisfying F3: zero overhead in scheduler,
 * Binder and mm paths).
 * ========================================================================= */
#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)

/* F4 lockless rate limit on static hint slots (CAS only, never sleeps). */
static bool pams_hint_rate_limit(u32 tgid, u64 window_ms, u64 now_ms)
{
	u32 h;
	long prev;

	if (!tgid)
		return false;
	h = hash_32(tgid, PAMS_HINT_BITS) & PAMS_HINT_MASK;
	atomic_long_set(&pams_hints[h].tgid_tag, (long)tgid);
	prev = atomic_long_read(&pams_hints[h].pf_next_ms);
	while (now_ms >= (u64)prev) {
		long next = (long)(now_ms + window_ms);

		if (atomic_long_cmpxchg(&pams_hints[h].pf_next_ms, prev, next) == prev)
			return true;
		prev = atomic_long_read(&pams_hints[h].pf_next_ms);
	}
	return false;
}

/* F1 / F2 fast trigger from pams_ttwu_hook / pams_binder_hook.
 * HARD CONSTRAINT (C2): never sleeps, never allocates, never takes blocking
 * locks, never calls wake_up_process()/ttwu. Only static ring push + irq_work.
 * Also performs F5 foreground filter in lockless manner via cached hint? F5
 * exact check (oom_score_adj under sighand) is done in pams_pf worker; here we
 * only filter PF_KTHREAD / PF_EXITING / NULL mm. */
static void pams_trigger_prefetch_fast(struct task_struct *target, u32 source)
{
	unsigned long flags;
	u64 now_ms, window_ms;
	u32 tgid;
	unsigned long mm_key;
	unsigned int next;

	if (!atomic_read(&pams_init_done) || atomic_read(&pams_stopping))
		return;
	if (!atomic_read(&pams_cfg.enabled) || !atomic_read(&pams_cfg.prefetch_enabled))
		return;
	if (pams_in_boot_grace(pams_now_ms()))
		return;
	if (!target)
		return;
	if (!pams_has_cap(PAMS_CAP_SWAP))
		return;

	{
		enum pams_mode mode = pams_get_mode();
		u8 ff = pams_f_tbl[mode & 3U];

		if (!(ff & 0x01U))
			return;
		if (mode == PAMS_MODE_ZRAM_ONLY && !atomic_read(&pams_cfg.pf_zram_ram_prefetch))
			return;
		if (source == 2 && !atomic_read(&pams_cfg.binder_prefetch_enabled))
			return;
	}

	if (READ_ONCE(target->flags) & (PF_KTHREAD | PF_EXITING))
		return;
	mm_key = (unsigned long)READ_ONCE(target->mm);
	if (!mm_key)
		return;
	tgid = (u32)READ_ONCE(target->tgid);
	if (!tgid)
		return;

	if (source == 1)
		PAMS_INC(wakeups_seen);
	else if (source == 2)
		PAMS_INC(binder_triggers);

	/* F4 lockless rate limit (checked before ring lock to filter storm). */
	now_ms = pams_now_ms();
	window_ms = (u64)atomic_read(&pams_cfg.pf_trigger_interval_ms);
	if (!pams_hint_rate_limit(tgid, window_ms, now_ms)) {
		PAMS_INC(pf_ratelimited);
		return;
	}

	/* Non-blocking ring insertion. */
	if (!spin_trylock_irqsave(&pams_pf_ring_lock, flags)) {
		PAMS_INC(pf_ratelimited);
		return;
	}
	next = (pams_pf_ring_head + 1) & PAMS_PF_RING_MASK;
	if (next != pams_pf_ring_tail) {
		pams_pf_ring[pams_pf_ring_head].tgid = tgid;
		pams_pf_ring[pams_pf_ring_head].mm_key = mm_key;
		pams_pf_ring[pams_pf_ring_head].source = source;
		pams_pf_ring_head = next;
		spin_unlock_irqrestore(&pams_pf_ring_lock, flags);
		PAMS_INC(pf_triggered);
		/* Kick via irq_work: never calls ttwu from inside ttwu hook. */
		pams_kick_pf_kthread();
	} else {
		spin_unlock_irqrestore(&pams_pf_ring_lock, flags);
		PAMS_INC(pf_ratelimited);
	}
}

/* F6 + F18 + F19 + F20: compute prefetch budget (0 = abort prefetch). */
static unsigned int pams_prefetch_budget_now(enum pams_mode mode, bool fg_sensitive)
{
	unsigned int f_flags = pams_f_tbl[mode & 3U];
	unsigned int base = (unsigned int)atomic_read(&pams_cfg.pf_pages_per_proc);
	unsigned int press_pct = (unsigned int)atomic_read(&pams_cfg.pf_pressure_swap_pct);
	unsigned int min_avail_pct = (unsigned int)atomic_read(&pams_cfg.pf_min_avail_mem_pct);
	unsigned int f6_src = pams_f6_src_tbl[mode & 3U];
	long free_swap = get_nr_swap_pages();
	long total_swap = READ_ONCE(total_swap_pages);
	unsigned long total_mb, avail_mb, avail_pct;
	long avail_pages = si_mem_available();

	if (!atomic_read(&pams_cfg.prefetch_enabled) || !atomic_read(&pams_cfg.enabled))
		return 0;
	if (!(f_flags & 0x01U))
		return 0;
	if (mode == PAMS_MODE_ZRAM_ONLY && !atomic_read(&pams_cfg.pf_zram_ram_prefetch))
		return 0;

	/* F6 pressure gating strictly follows the spec: gate on SWAP free space and
	 * zram mem_used_total (per mode), NOT on MemAvailable/sysinfo physical RAM
	 * (users who intentionally raise VM watermarks for low-RAM tuning must not
	 * have prefetch permanently disabled). Physical RAM guard is opt-in only
	 * via pf_min_avail_mem_pct > 0 (default 0 = disabled). */
	total_mb = totalram_pages >> (20 - PAGE_SHIFT);
	avail_mb = (avail_pages > 0) ? ((unsigned long)avail_pages >> (20 - PAGE_SHIFT)) : 0UL;
	avail_pct = total_mb ? (avail_mb * 100UL) / total_mb : 0;

	if ((f6_src & 0x01U) && total_swap > 0 &&
	    free_swap * 100L < total_swap * (long)press_pct) {
		PAMS_INC(pf_f6_skipped);
		return 0;
	}
	if ((f6_src & 0x02U) && !pams_zram_mem_below_cap()) {
		PAMS_INC(pf_f6_skipped);
		return 0;
	}
	if (f6_src & 0x04U) {
		PAMS_INC(pf_f6_skipped);
		return 0;
	}
	if (min_avail_pct > 0 && avail_pct < min_avail_pct) {
		PAMS_INC(pf_f6_skipped);
		return 0;
	}

	/* F18 dynamic budget based on free swap ratio (more free swap = more headroom
	 * to prefetch into RAM; tight swap = shrink prefetch to reduce pressure). */
	if (total_swap > 0) {
		if (free_swap * 100L < total_swap * (long)(press_pct * 2U))
			base = min_t(unsigned int, base, 8U);
		else if (free_swap * 2L > total_swap)
			base = min_t(unsigned int, base * 2U, 128U);
	}

	/* F19 storage load sensing & F20 foreground-sensitive degradation. */
	if (mode != PAMS_MODE_ZRAM_ONLY && pams_zram_backing_storage_busy())
		fg_sensitive = true;
	if (fg_sensitive && atomic_read(&pams_cfg.pf_low_prio))
		base = min_t(unsigned int, base, 8U);

	base = min_t(unsigned int, base, PAMS_PF_CANDS_MAX);
	/* zram-only hard cap: never exceed half of configured pf_pages_per_proc
	 * (applies AFTER F18 scaling so F18 can never bypass the half-budget rule). */
	if (!(f_flags & 0x04U)) {
		unsigned int half_cap = max_t(unsigned int,
			(unsigned int)atomic_read(&pams_cfg.pf_pages_per_proc) / 2U, 1U);

		base = min_t(unsigned int, base, half_cap);
	}
	return base;
}

struct pams_pf_cand {
	unsigned long addr;
	swp_entry_t entry;
	pte_t orig_pte;
	unsigned long sort_key;
};

struct pams_pf_scan_ctx {
	struct pams_pf_cand *list;
	unsigned int nr;
	unsigned int max_nr;
	unsigned long scanned;
	unsigned long scan_budget;
	unsigned long last_addr;
	unsigned long chunk_end;
};

static int pams_pf_hole(unsigned long addr, unsigned long end, struct mm_walk *walk)
{
	struct pams_pf_scan_ctx *ctx = walk->private;

	(void)addr;
	ctx->last_addr = min_t(unsigned long, end, ctx->chunk_end);
	return 0;
}

static int pams_pf_pmd_entry(pmd_t *pmd, unsigned long addr, unsigned long end,
			     struct mm_walk *walk)
{
	struct pams_pf_scan_ctx *ctx = walk->private;
	struct mm_struct *mm = walk->mm;
	struct vm_area_struct *vma = walk->vma;
	pte_t *pte, *orig_pte;
	spinlock_t *ptl;

	end = min_t(unsigned long, end, min(pmd_addr_end(addr, end), ctx->chunk_end));
	if (ctx->nr >= ctx->max_nr || ctx->scanned >= ctx->scan_budget) {
		ctx->last_addr = addr;
		return -EAGAIN;
	}
	if (!vma || !vma_is_anonymous(vma) ||
	    (vma->vm_flags & (VM_IO | VM_PFNMAP | VM_HUGETLB | VM_MIXEDMAP | VM_LOCKED | VM_SPECIAL))) {
		ctx->last_addr = end;
		return 0;
	}
	if (pmd_none(*pmd) || pmd_trans_unstable(pmd)) {
		ctx->last_addr = end;
		return 0;
	}
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
	if (pmd_trans_huge(*pmd)) {
		ctx->last_addr = end;
		return 0;
	}
#endif
	if (pmd_devmap(*pmd)) {
		ctx->last_addr = end;
		return 0;
	}
	if (end <= addr) {
		ctx->last_addr = end;
		return 0;
	}

	pte = pte_offset_map_lock(mm, pmd, addr, &ptl);
	orig_pte = pte;
	for (; addr < end; pte++, addr += PAGE_SIZE) {
		pte_t ptent = READ_ONCE(*pte);
		swp_entry_t entry = { .val = 0 };
		unsigned int p_idx;
		unsigned int present_bit, none_bit, non_swap_bit;

		if (ctx->nr >= ctx->max_nr || ctx->scanned >= ctx->scan_budget)
			break;
		ctx->scanned++;

		present_bit = pte_present(ptent) ? 1U : 0U;
		none_bit = pte_none(ptent) ? 1U : 0U;
		if (!present_bit && !none_bit)
			entry = pte_to_swp_entry(ptent);
		non_swap_bit = (!present_bit && !none_bit && non_swap_entry(entry)) ? 1U : 0U;

		/* F12 pure lookup table: index = bit2(non_swap) | bit1(none) | bit0(present).
		 * Only index 0 (!present && !none && !non_swap) has table value 1. */
		p_idx = (non_swap_bit << 2) | (none_bit << 1) | present_bit;
		if (pams_f12_pte_tbl[p_idx & 7U] && swp_offset(entry) != 0) {
			ctx->list[ctx->nr].addr = addr;
			ctx->list[ctx->nr].entry = entry;
			ctx->list[ctx->nr].orig_pte = ptent;
			ctx->list[ctx->nr].sort_key = swp_offset(entry);
			ctx->nr++;
		}
	}
	ctx->last_addr = addr;
	pte_unmap_unlock(orig_pte, ptl);
	return (ctx->nr >= ctx->max_nr || ctx->scanned >= ctx->scan_budget) ? -EAGAIN : 0;
}

static const struct mm_walk_ops pams_pf_walk_ops = {
	.pmd_entry = pams_pf_pmd_entry,
	.pte_hole = pams_pf_hole,
};

/* F15: sort by swap offset so adjacent swap slots are read back-to-back
 * and merged by blk_plug into larger sequential IO requests. */
static int pams_pf_cand_cmp(const void *a, const void *b)
{
	const struct pams_pf_cand *ca = a, *cb = b;

	if (ca->sort_key < cb->sort_key)
		return -1;
	if (ca->sort_key > cb->sort_key)
		return 1;
	return 0;
}

/*
 * Two-phase deadlock-free prefetch (strictly separated from mmap_sem):
 *
 * Phase A (caller holds mmap_sem read lock - NO allocation, NO page IO):
 *   Collect candidate swap entries; for each candidate call swap_duplicate()
 *   while holding pte_lock (swap_duplicate only takes spinlocks and uses
 *   GFP_ATOMIC for continuation blocks, never sleeps). This pins the swap
 *   slot reference count so the swap entry CANNOT be freed or reallocated to
 *   unrelated data after we drop mmap_sem (even during concurrent swapoff).
 *
 * Phase B (caller holds ONLY mm reference via mmget_not_zero(), NOT mmap_sem;
 *   wrapped in memalloc_noreclaim_save() so PF_MEMALLOC guarantees page_alloc.c
 *   skips __alloc_pages_direct_reclaim() and __alloc_pages_direct_compact()):
 *   Read each pinned entry into native swap cache via __read_swap_cache_async
 *   (which puts pages on LRU and handles refault tracking) and submit IO in
 *   blk_plug batches of 16 (64KB). Afterwards call swap_free() once per entry
 *   to release Phase A's reference (exact 1:1 accounting).
 *   No page->mem_cgroup is ever touched: do_swap_page() charges to the target
 *   mm's own memcg when mapping a page, and unused clean swapcache pages are
 *   reclaimed by the native VM.
 */
static void pams_issue_prefetch_entries(struct mm_struct *mm,
					struct pams_pf_cand *cands, unsigned int n,
					bool do_cluster, unsigned int *ok_out)
{
	unsigned int slice;
	unsigned int total_ok = 0;
	unsigned int batch = PAMS_PF_BATCH;

	(void)mm;
	/*
	 * pf_cluster_read_enable widens the plug window so more of the
	 * swap-offset-sorted candidates land in the same plug, giving the
	 * block layer a chance to merge the reads into larger sequential
	 * requests. It only changes the plug window: the actual read still
	 * goes through the native read_swap_cache_async() path.
	 */
	if (atomic_read(&pams_cfg.pf_cluster_read_enable))
		batch = PAMS_PF_CANDS_MAX;
	/* Pure native read_swap_cache_async() - identical to kernel readahead.
	 * It handles __read_swap_cache_async + swap_readpage + PageLocked + endio
	 * and puts pages on LRU itself. We NEVER manually lock/unlock/wait/delete
	 * pages, eliminating page-UAF or stuck-lock classes of bugs completely. */
	for (slice = 0; slice < n; slice += batch) {
		unsigned int j;
		unsigned int slice_end = min_t(unsigned int, n, slice + batch);
		struct blk_plug plug;

		blk_start_plug(&plug);
		for (j = slice; j < slice_end; j++) {
			struct page *pg;

			pg = read_swap_cache_async(cands[j].entry,
						   GFP_HIGHUSER_MOVABLE | __GFP_CMA | __GFP_NOWARN,
						   NULL, cands[j].addr, false);
			if (pg) {
				put_page(pg);	/* page remains alive on LRU / swap cache */
				total_ok++;
			}
		}
		blk_finish_plug(&plug);

		if (do_cluster)
			PAMS_INC(pf_batch_runs);
		cond_resched();
	}
	*ok_out = total_ok;
}

/* Release Phase A swap_duplicate() pins for all collected entries. */
static void pams_pf_release_pins(struct pams_pf_cand *cands, unsigned int nr)
{
	unsigned int i;

	for (i = 0; i < nr; i++) {
		if (cands[i].entry.val)
			swap_free(cands[i].entry);
	}
}

static int pams_pf_eligibility(struct task_struct *task, u32 source,
			       short *adj_out);

/* Prefetch worker for one target process (runs in pams-pfd kthread). */
static void pams_run_prefetch_req(u32 tgid, unsigned long mm_key, u32 source)
{
	struct task_struct *task = NULL;
	struct mm_struct *mm = NULL;
	struct pams_proc *pp = NULL;
	enum pams_mode mode;
	struct pams_pf_cand *cands = NULL;
	unsigned int budget_pages, collected = 0, ok_pages = 0;
	unsigned long start, limit_end, cursor_out = 0;
	bool fg_sensitive;
	unsigned int noreclaim_flags;

	if (!atomic_read(&pams_cfg.enabled) || !atomic_read(&pams_cfg.prefetch_enabled))
		return;
	if (atomic_read(&pams_stopping) || !mm_key || !tgid)
		return;
	if (pams_in_boot_grace(pams_now_ms()))
		return;

	mode = pams_get_mode();
	fg_sensitive = time_before(jiffies, READ_ONCE(pams_fg_active_until));
	budget_pages = pams_prefetch_budget_now(mode, fg_sensitive);
	if (!budget_pages)
		return;

	task = pams_get_leader_by_tgid(tgid);
	if (!task || (task->flags & (PF_KTHREAD | PF_EXITING)))
		goto out;

	task_lock(task);
	if (!(task->flags & PF_EXITING) && task->mm && (unsigned long)task->mm == mm_key) {
		mm = task->mm;
		if (!mmget_not_zero(mm))
			mm = NULL;
	}
	task_unlock(task);
	if (!mm)
		goto out;

	/*
	 * Same eligibility predicate as the fast pre-check: never a different
	 * condition set, never a silent drop. The fast check already filtered
	 * (and counted) most rejects; this one closes the race window where
	 * oom_score_adj or the task state changed after enqueue.
	 */
	{
		int verdict = pams_pf_eligibility(task, source, NULL);

		if (verdict == -2) {
			PAMS_INC(pf_f5_skipped);
			goto out;
		}
		if (verdict == -3) {
			PAMS_INC(pf_bg_wake_skipped);
			goto out;
		}
		if (verdict) {
			PAMS_INC(pf_job_misc_skipped);
			goto out;
		}
	}

	/* Allocate candidate buffer WITHOUT holding mmap_sem. */
	cands = kmalloc_array(PAMS_PF_CANDS_MAX, sizeof(*cands), GFP_KERNEL);
	if (!cands)
		goto out;

	/* ===== Phase A: pure scan under mmap_sem read lock (no alloc, no IO) ===== */
	if (!down_read_trylock(&mm->mmap_sem))
		goto out_free;

	limit_end = min_t(unsigned long, mm->highest_vm_end, TASK_SIZE);
	pp = pams_lookup_proc_mm_ref(mm_key);
	start = pp ? READ_ONCE(pp->pf_cursor) : 0;
	if (start >= limit_end)
		start = 0;

	{
		struct pams_pf_scan_ctx ctx;
		unsigned long seg_lo, seg_hi, addr;
		unsigned int pass, v_idx;
		unsigned int scan_cap = budget_pages * 2U;

		if (scan_cap < budget_pages || scan_cap > PAMS_PF_CANDS_MAX)
			scan_cap = PAMS_PF_CANDS_MAX;

		memset(&ctx, 0, sizeof(ctx));
		ctx.list = cands;
		ctx.max_nr = scan_cap;
		ctx.scan_budget = (unsigned long)atomic_read(&pams_cfg.pf_scan_budget);
		if (ctx.scan_budget < 1024UL)
			ctx.scan_budget = 1024UL;

		/* F11 cursor-accurate scan: two segments [start, limit_end) then [0, start)
		 * (wrap-around), stopping IMMEDIATELY when budget or candidate cap is hit
		 * and remembering the EXACT address where we stopped (no skipping rest of VMA). */
		for (pass = 0; pass < 2; pass++) {
			bool stop_scan = false;

			seg_lo = (pass == 0) ? start : 0;
			seg_hi = (pass == 0) ? limit_end : start;
			addr = seg_lo;

			while (addr < seg_hi && !stop_scan) {
				struct vm_area_struct *vma = find_vma(mm, addr);
				unsigned long b, sub;

				if (!vma || vma->vm_start >= seg_hi) {
					addr = seg_hi;
					break;
				}
				if (addr < vma->vm_start)
					addr = vma->vm_start;
				b = min_t(unsigned long, seg_hi, vma->vm_end);

				v_idx = (vma_is_anonymous(vma) ? 0U : 2U) |
					((vma->vm_flags & (VM_IO | VM_PFNMAP | VM_HUGETLB | VM_MIXEDMAP | VM_LOCKED | VM_SPECIAL)) ? 1U : 0U);
				sub = addr;
				if (pams_f12_vma_tbl[v_idx & 3U]) {
					while (sub < b) {
						unsigned long sub_end;

						if (ctx.nr >= ctx.max_nr || ctx.scanned >= ctx.scan_budget ||
						    (unsigned int)ctx.nr >= budget_pages) {
							stop_scan = true;
							break;
						}
						sub_end = min_t(unsigned long, b, sub + 64UL * PAGE_SIZE);
						ctx.chunk_end = sub_end;
						ctx.last_addr = sub;
						walk_page_range(mm, sub, sub_end, &pams_pf_walk_ops, &ctx);
						/* Always advance sub strictly by >= 1 page */
						if (ctx.last_addr <= sub)
							sub += PAGE_SIZE;
						else
							sub = min_t(unsigned long, sub_end, ctx.last_addr);
					}
					addr = sub;
				} else {
					addr = b;
				}
				if (addr <= sub && pams_f12_vma_tbl[v_idx & 3U])
					addr = min_t(unsigned long, b, addr + PAGE_SIZE);
				if (stop_scan)
					break;
				if (addr >= b)
					addr = b;
				/* Next VMA */
				if (!stop_scan)
					addr = b;
			}
			/* For segment 0: save exact resume point; if completed segment 0, try segment 1 too */
			if (!stop_scan) {
				/* segment finished completely */
				if (pass == 1)
					cursor_out = 0UL;
				continue;
			} else {
				cursor_out = addr;
				break;
			}
		}
		if (cursor_out >= limit_end || (limit_end == 0))
			cursor_out = 0UL;

		PAMS_ADD(pf_scanned_pages, ctx.scanned);
		if (pp)
			WRITE_ONCE(pp->pf_cursor, cursor_out);

		/* Pin swap slots via swap_duplicate() for candidates to be read.
		 * Do it inside mmap_sem (after walk completed) so VMA PTEs are
		 * still intact for the selected addresses. */
		{
			unsigned int i, pinned = 0;

			for (i = 0; i < ctx.nr && pinned < budget_pages; i++) {
				pgd_t *pgd = pgd_offset(mm, cands[i].addr);
				p4d_t *p4d;
				pud_t *pud;
				pmd_t *pmd;
				pte_t *pte;
				spinlock_t *ptl;
				bool still_valid = false;

				if (pgd_none_or_clear_bad(pgd))
					continue;
				p4d = p4d_offset(pgd, cands[i].addr);
				if (p4d_none_or_clear_bad(p4d))
					continue;
				pud = pud_offset(p4d, cands[i].addr);
				if (pud_none_or_clear_bad(pud))
					continue;
				pmd = pmd_offset(pud, cands[i].addr);
				if (pmd_none(*pmd) || pmd_trans_unstable(pmd) || pmd_devmap(*pmd))
					continue;
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
				if (pmd_trans_huge(*pmd))
					continue;
#endif
				pte = pte_offset_map_lock(mm, pmd, cands[i].addr, &ptl);
				if (pte_same(*pte, cands[i].orig_pte) && is_swap_pte(*pte) &&
				    pte_to_swp_entry(*pte).val == cands[i].entry.val &&
				    swap_duplicate(cands[i].entry) == 0)
					still_valid = true;
				pte_unmap_unlock(pte, ptl);

				if (still_valid) {
					/* Compact pinned entries to front of array. */
					if (pinned != i)
						cands[pinned] = cands[i];
					pinned++;
				}
			}
			collected = pinned;
		}
	}
	up_read(&mm->mmap_sem);

	/* ===== Phase B: IO without mmap_sem, with PF_MEMALLOC (zero direct reclaim) ===== */
	if (collected) {
		/* F15: sort candidates by swap slot offset for sequential IO locality. */
		sort(cands, collected, sizeof(*cands), pams_pf_cand_cmp, NULL);
		PAMS_INC(pf_submitted);
		noreclaim_flags = memalloc_noreclaim_save();
		pams_issue_prefetch_entries(mm, cands, collected,
					    !!(pams_f_tbl[mode & 3U] & 0x02U),
					    &ok_pages);
		memalloc_noreclaim_restore(noreclaim_flags);
		PAMS_ADD(pf_pages_ok, ok_pages);
		pams_pf_release_pins(cands, collected);
	}

out_free:
	kfree(cands);
out:
	if (pp)
		pams_proc_put(pp);
	if (mm)
		mmput(mm);
	if (task)
		put_task_struct(task);
}

/*
 * Shared eligibility predicate used by BOTH the fast pre-check and the slow
 * path, so the two can never disagree (a job must never be accepted at
 * enqueue and then silently dropped later).
 *
 * Returns:
 *   0  = job is acceptable
 *  -1  = no task / exiting / kthread  (misc skip)
 *  -2  = foreground/critical adj      (F5 skip)
 *  -3  = background-wake filter        (pf_bg_wake_enable)
 *
 * `adj_out` receives the observed oom_score_adj when available.
 */
static int pams_pf_eligibility(struct task_struct *task, u32 source,
			       short *adj_out)
{
	unsigned long flags;
	struct sighand_struct *sighand;
	short adj = OOM_SCORE_ADJ_DEFAULT;
	bool ok_adj = false;
	int verdict = 0;

	if (!task || (task->flags & (PF_KTHREAD | PF_EXITING))) {
		verdict = -1;
		goto out;
	}
	if (source == 3)	/* explicit sysfs request: skip all filters */
		goto out;

	sighand = lock_task_sighand(task, &flags);
	if (sighand) {
		if (task->signal) {
			adj = task->signal->oom_score_adj;
			ok_adj = true;
		}
		unlock_task_sighand(task, &flags);
	}
	if (!ok_adj || adj < atomic_read(&pams_cfg.min_oom_score_adj)) {
		verdict = -2;
		goto out;
	}
	/*
	 * pf_bg_wake_enable (default 1 = keep the original behaviour):
	 * when explicitly set to 0, only interactive wakeups (source=ttwu from
	 * a process that is not asleep-background) keep prefetching; the
	 * background heartbeat prefetch is suppressed.
	 */
	if (source == 1 && !atomic_read(&pams_cfg.pf_bg_wake_enable)) {
		verdict = -3;
		goto out;
	}
out:
	if (adj_out)
		*adj_out = adj;
	return verdict;
}

/* Fast non-sleeping eligibility pre-check before queue-head sleep (F5/F7).
 * Uses the SAME predicate as the slow path, and always accounts every drop. */
static bool pams_pf_fast_should_skip(u32 tgid, u32 source)
{
	struct task_struct *task;
	int verdict;

	task = pams_get_leader_by_tgid(tgid);
	if (!task) {
		PAMS_INC(pf_job_misc_skipped);
		return true;
	}
	verdict = pams_pf_eligibility(task, source, NULL);
	put_task_struct(task);

	if (!verdict)
		return false;
	switch (verdict) {
	case -2:
		PAMS_INC(pf_f5_skipped);
		PAMS_INC(pf_f5_fast_drop);
		break;
	case -3:
		PAMS_INC(pf_bg_wake_skipped);
		break;
	default:
		PAMS_INC(pf_job_misc_skipped);
		break;
	}
	return true;
}

static int pams_pf_main(void *data)
{
	while (!kthread_should_stop() && !atomic_read(&pams_stopping)) {
		struct pams_pf_req req;
		unsigned long flags;
		bool have = false;

		spin_lock_irqsave(&pams_pf_ring_lock, flags);
		if (pams_pf_ring_tail != pams_pf_ring_head) {
			req = pams_pf_ring[pams_pf_ring_tail];
			pams_pf_ring_tail = (pams_pf_ring_tail + 1) & PAMS_PF_RING_MASK;
			have = true;
		}
		spin_unlock_irqrestore(&pams_pf_ring_lock, flags);

		if (!have) {
			wait_event_interruptible_timeout(pams_pf_wait,
							 pams_pf_ring_tail != pams_pf_ring_head ||
							 kthread_should_stop() || atomic_read(&pams_stopping),
							 msecs_to_jiffies(2000));
			continue;
		}

		/* Filter F5 foreground/invalid jobs BEFORE sleeping on the queue head so
		 * rejected tasks never add 3~8ms latency to valid background prefetches. */
		if (pams_pf_fast_should_skip(req.tgid, req.source))
			continue;

		/* Let the just-woken thread fault its hottest pages first; issue
		 * background prefetch shortly after to avoid t=0 IO contention. */
		usleep_range(3000, 8000);
		pams_run_prefetch_req(req.tgid, req.mm_key, req.source);
		cond_resched();
	}
	return 0;
}
#endif /* CONFIG_ZRAM_PAMS_PREFETCH */

/* =========================================================================
 * Exported hooks invoked from patched shared kernel files (C2 compliant:
 * non-sleeping, no memory allocation, no mutex/rwsem, no recursive ttwu).
 * ========================================================================= */
void pams_ttwu_hook(struct task_struct *p)
{
	u32 tgid, h;
	u64 now_ms;

	if (!p || !atomic_read(&pams_init_done) || atomic_read(&pams_stopping))
		return;
	if (!atomic_read(&pams_cfg.enabled))
		return;
	if (READ_ONCE(p->flags) & (PF_KTHREAD | PF_EXITING))
		return;
	tgid = READ_ONCE(p->tgid);
	if (!tgid)
		return;

	/* S6 wakeup record: strictly lockless atomic writes ONLY. Never touches
	 * refcount, never calls kfree_rcu/kmalloc, never takes spinlocks with
	 * side effects, because ttwu callers may run in IRQ/softirq/RCU context.
	 * S4/S5 consult last_wake_ms (wake_holdoff_ms) and the S1 sampler skips
	 * waking procs so a recently woken process is never treated as cold. */
	now_ms = pams_now_ms();
	h = hash_32(tgid, PAMS_HINT_BITS) & PAMS_HINT_MASK;
	atomic_long_set(&pams_hints[h].tgid_tag, (long)tgid);
	atomic_long_set(&pams_hints[h].last_wake_ms, (long)now_ms);

	/* S6 immediate cold-flag reset: reset cold_since_ms=0 and grade=HOT on the
	 * tracked record matching this tgid. O(1) average bucket scan under rcu_read_lock
	 * (non-sleeping, safe in IRQ-off ttwu hook; kfree_rcu cannot free during RCU read
	 * section, and we only write plain scalars via WRITE_ONCE, never touch ptrs/refs). */
	{
		unsigned long mkey = (unsigned long)atomic_long_read(&pams_hint_mm_keys[h]);
		struct hlist_head *head;
		struct pams_proc *pp;

		if (mkey) {
			head = &pams_proc_ht[hash_long(mkey, PAMS_PROC_HT_BITS) & PAMS_HT_MASK];
			rcu_read_lock();
			hlist_for_each_entry_rcu(pp, head, node) {
				if (READ_ONCE(pp->tgid) == tgid) {
					WRITE_ONCE(pp->last_wake_ms, now_ms);
					WRITE_ONCE(pp->cold_since_ms, 0);
					WRITE_ONCE(pp->grade, PAMS_GRADE_HOT);
					break;
				}
			}
			rcu_read_unlock();
		}
	}

#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
	pams_trigger_prefetch_fast(p, 1);
#endif
}

void pams_binder_hook(struct task_struct *target_tsk)
{
#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
	if (!atomic_read(&pams_init_done) || !atomic_read(&pams_cfg.enabled) ||
	    !atomic_read(&pams_cfg.prefetch_enabled) ||
	    !atomic_read(&pams_cfg.binder_prefetch_enabled))
		return;
	pams_trigger_prefetch_fast(target_tsk, 2);
#else
	(void)target_tsk;
#endif
}

/* =========================================================================
 * S9 and F21 sysfs interface (/sys/kernel/mm/pams directory)
 * ========================================================================= */
static const char * const pams_mode_names[4] = { "none", "zram-only", "legacy-swap", "full" };

static ssize_t mode_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	unsigned int caps = (unsigned int)atomic_read(&pams_caps_snap);
	unsigned int m = (unsigned int)pams_get_mode() & 3U;

	return scnprintf(buf, PAGE_SIZE, "%s (id=%u, caps=0x%x, zram_mem_used=%lu)\n",
			 pams_mode_names[m], m, caps, pams_zram_get_swap_mem_used_bytes());
}

static ssize_t stats_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	unsigned long h, w, c, f, flags;
	unsigned int m;

	spin_lock_irqsave(&pams_proc_lock, flags);
	h = pams_grade_counts[0];
	w = pams_grade_counts[1];
	c = pams_grade_counts[2];
	f = pams_grade_counts[3];
	spin_unlock_irqrestore(&pams_proc_lock, flags);
	m = (unsigned int)pams_get_mode() & 3U;

	return scnprintf(buf, PAGE_SIZE,
			"mode: %s\ncapabilities_hex: 0x%x\n"
			"processes_hot: %lu\nprocesses_warm: %lu\nprocesses_cold: %lu\nprocesses_frigid: %lu\n"
			"cold_total_rss_mb: %lu\n"
			"samples: %ld\ndemoted_pages: %ld\nswapped_out_pages: %ld\n"
			"marked_idle_pages: %ld\nwritten_back_pages: %ld\n"
			"s8_rejected: %ld\ns4_capacity_fail: %ld\ns7_gate_skip: %ld\nzram_over_limit_events: %ld\n"
			"mode_changes: %ld\nfrozen_bypass: %ld\ns6_holdoff_skips: %ld\n"
			"zram_relief_success: %ld\nzram_relief_fail: %ld\n"
			"s4_kept_ref_pages: %ld\n"
			"wb_batched_pages: %ld\nwb_batches: %ld\n"
			"wb_limit_guard_stops: %ld\nforce_wb_calls: %ld\n"
			"s4_watermark_skip: %ld\ns4_cold_time_skip: %ld\n"
			"s4_cursor_moved: %ld\ns5_idle_only_skips: %ld\n"
			"wb_hook_calls: %ld\nwb_hook_pages: %ld\nauto_wb_pages: %ld\n"
			"s5_skipped_no_backing: %ld\ns4_backoff_skips: %ld\n",
			pams_mode_names[m], (unsigned int)atomic_read(&pams_caps_snap),
			h, w, c, f,
			READ_ONCE(pams_total_cold_rss_pages) >> (20 - PAGE_SHIFT),
			PAMS_READ(samples), PAMS_READ(demoted_pages), PAMS_READ(swapped_out_pages),
			PAMS_READ(marked_idle_pages), PAMS_READ(written_back_pages),
			PAMS_READ(s8_rejected), PAMS_READ(s4_capacity_fail), PAMS_READ(s7_gate_skip),
			PAMS_READ(zram_over_limit_events), PAMS_READ(mode_changes),
			PAMS_READ(frozen_bypass), PAMS_READ(s6_holdoff_skips),
			PAMS_READ(zram_relief_success), PAMS_READ(zram_relief_fail),
			PAMS_READ(s4_kept_ref_pages),
			PAMS_READ(wb_batched_pages), PAMS_READ(wb_batches),
			PAMS_READ(wb_limit_guard_stops), PAMS_READ(force_wb_calls),
			PAMS_READ(s4_watermark_skip), PAMS_READ(s4_cold_time_skip),
			PAMS_READ(s4_cursor_moved), PAMS_READ(s5_idle_only_skips),
			PAMS_READ(wb_hook_calls), PAMS_READ(wb_hook_pages),
			PAMS_READ(auto_wb_pages), PAMS_READ(s5_skipped_no_backing),
			PAMS_READ(s4_backoff_skips));
}

static ssize_t pf_stats_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE,
			"wakeups: %ld\nbinder_triggers: %ld\npf_triggered: %ld\npf_ratelimited: %ld\n"
			"pf_f5_skipped: %ld\npf_f5_fast_drop: %ld\npf_f6_skipped: %ld\n"
			"pf_bg_wake_skipped: %ld\npf_job_misc_skipped: %ld\n"
			"pf_submitted_jobs: %ld\npf_scanned_pages: %ld\npf_pages_ok: %ld\npf_failed: %ld\n"
			"pf_batch_runs: %ld\npf_legacy_cluster_pages: %ld\n",
			PAMS_READ(wakeups_seen), PAMS_READ(binder_triggers), PAMS_READ(pf_triggered),
			PAMS_READ(pf_ratelimited), PAMS_READ(pf_f5_skipped), PAMS_READ(pf_f5_fast_drop), PAMS_READ(pf_f6_skipped),
			PAMS_READ(pf_bg_wake_skipped), PAMS_READ(pf_job_misc_skipped),
			PAMS_READ(pf_submitted), PAMS_READ(pf_scanned_pages),
			PAMS_READ(pf_pages_ok), PAMS_READ(pf_failed), PAMS_READ(pf_batch_runs),
			PAMS_READ(pf_legacy_cluster_pages));
}

struct pams_attr_entry {
	struct kobj_attribute ka;
	atomic_t *var;
	int min_val;
	int max_val;
};

static ssize_t pams_int_store(struct kobject *kobj, struct kobj_attribute *attr,
			      const char *buf, size_t len)
{
	struct pams_attr_entry *e = container_of(attr, struct pams_attr_entry, ka);
	int val, ret;

	ret = kstrtoint(buf, 10, &val);
	if (ret)
		return ret;
	if (val < e->min_val || val > e->max_val)
		return -EINVAL;
	atomic_set(e->var, val);
	return len;
}

static ssize_t pams_int_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct pams_attr_entry *e = container_of(attr, struct pams_attr_entry, ka);

	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(e->var));
}

#define PAMS_TUNABLE_ATTR(_name, _field, _min, _max) \
	static struct pams_attr_entry pams_attr_##_name = { \
		.ka = __ATTR(_name, 0644, pams_int_show, pams_int_store), \
		.var = &pams_cfg._field, .min_val = (_min), .max_val = (_max), \
	}

PAMS_TUNABLE_ATTR(enabled, enabled, 0, 1);
PAMS_TUNABLE_ATTR(prefetch_enabled, prefetch_enabled, 0, 1);
PAMS_TUNABLE_ATTR(zram_only_prefetch, pf_zram_ram_prefetch, 0, 1);
PAMS_TUNABLE_ATTR(binder_prefetch, binder_prefetch_enabled, 0, 1);
PAMS_TUNABLE_ATTR(sample_period_ms, sample_period_ms, 500, 60000);
PAMS_TUNABLE_ATTR(cpu_low_pct, cpu_low_pct, 1, 100);
PAMS_TUNABLE_ATTR(pf_low_per_sec, pf_low_per_sec, 0, 100000);
PAMS_TUNABLE_ATTR(cold_min_ms, cold_min_ms, 1000, 3600000);
PAMS_TUNABLE_ATTR(frigid_ms, frigid_ms, 5000, 86400000);
PAMS_TUNABLE_ATTR(rss_min_mb, rss_min_mb, 1, 65536);
PAMS_TUNABLE_ATTR(batch_pages, batch_pages, 16, 16384);
PAMS_TUNABLE_ATTR(swapout_proc_budget, swapout_proc_budget, 16, 1048576);
PAMS_TUNABLE_ATTR(swapout_global_budget, swapout_global_budget, 16, 4194304);
PAMS_TUNABLE_ATTR(wb_global_budget, wb_global_budget, 16, 4194304);
PAMS_TUNABLE_ATTR(zram_mem_max_pct, zram_mem_max_pct, 1, 95);
PAMS_TUNABLE_ATTR(mem_low_watermark_pct, mem_low_watermark_pct, 0, 80);
PAMS_TUNABLE_ATTR(cold_rss_high_mb, cold_rss_high_mb, 16, 65536);
PAMS_TUNABLE_ATTR(min_oom_score_adj, min_oom_score_adj, -1000, 1000);
PAMS_TUNABLE_ATTR(pf_trigger_interval_ms, pf_trigger_interval_ms, 50, 60000);
PAMS_TUNABLE_ATTR(pf_scan_budget, pf_scan_budget, 256, 1048576);
PAMS_TUNABLE_ATTR(pf_pages_per_proc, pf_pages_per_proc, 1, 256);
PAMS_TUNABLE_ATTR(pf_pressure_swap_pct, pf_pressure_swap_pct, 1, 90);
PAMS_TUNABLE_ATTR(pf_min_avail_mem_pct, pf_min_avail_mem_pct, 0, 60);
PAMS_TUNABLE_ATTR(pf_low_prio, pf_low_prio, 0, 1);
PAMS_TUNABLE_ATTR(wake_holdoff_ms, wake_holdoff_ms, 0, 60000);
PAMS_TUNABLE_ATTR(ext_wb_active_pages, ext_wb_active_pages, 1, 65536);
PAMS_TUNABLE_ATTR(boot_grace_ms, boot_grace_ms, 0, 3600000);
PAMS_TUNABLE_ATTR(swap_frozen_enabled, swap_frozen_enabled, 0, 1);
PAMS_TUNABLE_ATTR(keep_wb_clean_base, keep_wb_clean_base, 0, 1);
PAMS_TUNABLE_ATTR(target_avail_mb, target_avail_mb, 0, 1048576);
PAMS_TUNABLE_ATTR(auto_writeback_enable, auto_writeback_enable, 0, 1);
PAMS_TUNABLE_ATTR(wb_batch_pages, wb_batch_pages, 1, 64);
PAMS_TUNABLE_ATTR(require_idle, require_idle, 0, 1);
PAMS_TUNABLE_ATTR(writeback_hook_enable, writeback_hook_enable, 0, 1);
PAMS_TUNABLE_ATTR(auto_wb_cool_ms, auto_wb_cool_ms, 0, 3600000);
PAMS_TUNABLE_ATTR(pf_bg_wake_enable, pf_bg_wake_enable, 0, 1);
PAMS_TUNABLE_ATTR(pf_cluster_read_enable, pf_cluster_read_enable, 0, 1);

static struct kobj_attribute pams_mode_attr = __ATTR_RO(mode);
static struct kobj_attribute pams_stats_attr = __ATTR_RO(stats);
static struct kobj_attribute pams_pf_stats_attr = __ATTR(pf_stats, 0444, pf_stats_show, NULL);

/* Force one S3+S4 pass for PID (root only; strictly enforces S8 safety and
 * NEVER triggers S5 flash writeback; use force_idle_writeback for flash). */
static ssize_t force_s4_store(struct kobject *kobj, struct kobj_attribute *attr,
			      const char *buf, size_t len)
{
	u32 pid;
	struct task_struct *t;
	struct pams_proc *pp;
	struct mm_struct *mm = NULL;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (kstrtou32(buf, 10, &pid) || !pid)
		return -EINVAL;
	t = pams_get_leader_by_tgid(pid);
	if (!t)
		return -ESRCH;
	task_lock(t);
	if (t->mm && !(t->flags & (PF_KTHREAD | PF_EXITING))) {
		mm = t->mm;
		if (!mmget_not_zero(mm))
			mm = NULL;
	}
	task_unlock(t);
	put_task_struct(t);
	if (!mm)
		return -ESRCH;

	pp = pams_find_or_create_proc((unsigned long)mm, pid);
	if (pp) {
		/* Manual swapout only (S3+S4): never forces S5 writeback to flash. */
		pams_exec_s_jobs(pp, PAMS_SJOB_S3 | PAMS_SJOB_S4, true);
		pams_proc_put(pp);
	}
	mmput(mm);
	return len;
}
static struct kobj_attribute pams_force_s4_attr = __ATTR(force_swapout_pid, 0200, NULL, force_s4_store);

static ssize_t force_pf_store(struct kobject *kobj, struct kobj_attribute *attr,
			      const char *buf, size_t len)
{
#if !IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
	return -EOPNOTSUPP;
#else
	u32 pid;
	struct task_struct *t;
	unsigned long flags, mm_key;
	unsigned int next;
	bool queued = false;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (kstrtou32(buf, 10, &pid) || !pid)
		return -EINVAL;
	t = pams_get_leader_by_tgid(pid);
	if (!t)
		return -ESRCH;
	task_lock(t);
	mm_key = (t->mm && !(t->flags & PF_KTHREAD)) ? (unsigned long)t->mm : 0UL;
	task_unlock(t);
	if (mm_key) {
		spin_lock_irqsave(&pams_pf_ring_lock, flags);
		next = (pams_pf_ring_head + 1) & PAMS_PF_RING_MASK;
		if (next != pams_pf_ring_tail) {
			pams_pf_ring[pams_pf_ring_head].tgid = pid;
			pams_pf_ring[pams_pf_ring_head].mm_key = mm_key;
			pams_pf_ring[pams_pf_ring_head].source = 3;
			pams_pf_ring_head = next;
			queued = true;
		}
		spin_unlock_irqrestore(&pams_pf_ring_lock, flags);
		if (queued)
			pams_kick_pf_kthread();
	}
	put_task_struct(t);
	return len;
#endif
}
static struct kobj_attribute pams_force_pf_attr = __ATTR(force_prefetch_pid, 0200, NULL, force_pf_store);

/*
 * Manual bulk writeback control node (root only).
 *   echo 0 : write back only slots already marked ZRAM_IDLE
 *   echo 1 : mark every eligible slot IDLE first, then write them all
 *            (equivalent to "echo all > idle; echo idle > writeback")
 *   echo 2 : full one-shot cold migration: first S4-swap cold pages of all
 *            eligible background processes into zram, then flush the zram
 *            pool to flash (so one command moves GB of RAM to flash).
 */
static ssize_t force_idle_writeback_store(struct kobject *kobj,
					  struct kobj_attribute *attr,
					  const char *buf, size_t len)
{
	unsigned int mode;
	unsigned long written = 0;
	bool stopped_by_limit = false;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (kstrtouint(buf, 10, &mode) || mode > 2)
		return -EINVAL;
	if (atomic_read(&pams_stopping))
		return -ESHUTDOWN;

	PAMS_INC(force_wb_calls);

	if (mode == 2) {
		/*
		 * One-shot cold migration: run a forced S4 pass on every tracked
		 * process to push cold anonymous pages into the zram RAM pool,
		 * then flush the pool to flash. S8 is still enforced inside
		 * pams_exec_s_jobs(), so foreground/critical processes are safe.
		 */
		unsigned int i, nr = 0;
		unsigned long flags;

		mutex_lock(&pams_walk_mutex);
		spin_lock_irqsave(&pams_proc_lock, flags);
		if (pams_walk_buf) {
			int bkt;

			for (bkt = 0; bkt < PAMS_PROC_HT_SIZE; bkt++) {
				struct pams_proc *pp;

				hlist_for_each_entry(pp, &pams_proc_ht[bkt], node) {
					if (nr >= PAMS_MAX_TRACKED)
						break;
					if (refcount_inc_not_zero(&pp->refs))
						pams_walk_buf[nr++] = pp;
				}
				if (nr >= PAMS_MAX_TRACKED)
					break;
			}
		}
		spin_unlock_irqrestore(&pams_proc_lock, flags);

		pams_sort_walk_buf_by_rss_desc(pams_walk_buf, nr);
		for (i = 0; i < nr; i++) {
			struct pams_proc *pp = pams_walk_buf[i];

			if (!pp)
				continue;
			pams_walk_buf[i] = NULL;
			pams_exec_s_jobs(pp, PAMS_SJOB_S4, true);
			pams_proc_put(pp);
			cond_resched();
		}
		mutex_unlock(&pams_walk_mutex);
	}

	ret = pams_zram_bulk_writeback(mode == 2 ? 1U : mode, 0,
				       &written, &stopped_by_limit);
	if (ret < 0 && !written)
		return ret;
	if (written)
		PAMS_ADD(written_back_pages, written);

	pr_info("PAMS: force_idle_writeback mode=%u wrote=%lu pages limited=%d\n",
		mode, written, stopped_by_limit ? 1 : 0);
	return len;
}
static struct kobj_attribute pams_force_wb_attr =
	__ATTR(force_idle_writeback, 0200, NULL, force_idle_writeback_store);

static struct attribute *pams_attrs[] = {
	&pams_mode_attr.attr,
	&pams_stats_attr.attr,
	&pams_pf_stats_attr.attr,
	&pams_force_s4_attr.attr,
	&pams_force_pf_attr.attr,
	&pams_force_wb_attr.attr,
	&pams_attr_enabled.ka.attr,
	&pams_attr_prefetch_enabled.ka.attr,
	&pams_attr_zram_only_prefetch.ka.attr,
	&pams_attr_binder_prefetch.ka.attr,
	&pams_attr_sample_period_ms.ka.attr,
	&pams_attr_cpu_low_pct.ka.attr,
	&pams_attr_pf_low_per_sec.ka.attr,
	&pams_attr_cold_min_ms.ka.attr,
	&pams_attr_frigid_ms.ka.attr,
	&pams_attr_rss_min_mb.ka.attr,
	&pams_attr_batch_pages.ka.attr,
	&pams_attr_swapout_proc_budget.ka.attr,
	&pams_attr_swapout_global_budget.ka.attr,
	&pams_attr_wb_global_budget.ka.attr,
	&pams_attr_zram_mem_max_pct.ka.attr,
	&pams_attr_mem_low_watermark_pct.ka.attr,
	&pams_attr_cold_rss_high_mb.ka.attr,
	&pams_attr_min_oom_score_adj.ka.attr,
	&pams_attr_pf_trigger_interval_ms.ka.attr,
	&pams_attr_pf_scan_budget.ka.attr,
	&pams_attr_pf_pages_per_proc.ka.attr,
	&pams_attr_pf_pressure_swap_pct.ka.attr,
	&pams_attr_pf_min_avail_mem_pct.ka.attr,
	&pams_attr_pf_low_prio.ka.attr,
	&pams_attr_wake_holdoff_ms.ka.attr,
	&pams_attr_ext_wb_active_pages.ka.attr,
	&pams_attr_boot_grace_ms.ka.attr,
	&pams_attr_swap_frozen_enabled.ka.attr,
	&pams_attr_keep_wb_clean_base.ka.attr,
	&pams_attr_target_avail_mb.ka.attr,
	&pams_attr_auto_writeback_enable.ka.attr,
	&pams_attr_wb_batch_pages.ka.attr,
	&pams_attr_require_idle.ka.attr,
	&pams_attr_writeback_hook_enable.ka.attr,
	&pams_attr_auto_wb_cool_ms.ka.attr,
	&pams_attr_pf_bg_wake_enable.ka.attr,
	&pams_attr_pf_cluster_read_enable.ka.attr,
	NULL,
};

static struct attribute_group pams_attr_group = {
	.name = "pams",
	.attrs = pams_attrs,
};

static int pams_sample_main(void *data)
{
	while (!kthread_should_stop() && !atomic_read(&pams_stopping)) {
		int period_ms = atomic_read(&pams_cfg.sample_period_ms);
		long remain;

		if (period_ms < 500)
			period_ms = 500;
		if (atomic_read(&pams_cfg.enabled))
			pams_s1_sample_all();

		remain = msecs_to_jiffies(period_ms);
		while (remain > 0 && !kthread_should_stop() && !atomic_read(&pams_stopping))
			remain = schedule_timeout_interruptible(remain);
	}
	return 0;
}

static int __init pams_init(void)
{
	int ret, i;

	for (i = 0; i < PAMS_PROC_HT_SIZE; i++)
		INIT_HLIST_HEAD(&pams_proc_ht[i]);
	for (i = 0; i < PAMS_HINT_SIZE; i++) {
		atomic_long_set(&pams_hint_mm_keys[i], 0);
		atomic_long_set(&pams_hints[i].tgid_tag, 0);
		atomic_long_set(&pams_hints[i].last_wake_ms, 0);
		atomic_long_set(&pams_hints[i].pf_next_ms, 0);
	}
	init_irq_work(&pams_s_irq_work, pams_s_irq_work_fn);
	spin_lock_init(&pams_s_ring_lock);
#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
	init_irq_work(&pams_pf_irq_work, pams_pf_irq_work_fn);
	spin_lock_init(&pams_pf_ring_lock);
#endif

	pams_walk_buf = kcalloc(PAMS_MAX_TRACKED, sizeof(*pams_walk_buf), GFP_KERNEL);
	pams_scan_tasks = kcalloc(PAMS_MAX_SCAN_TASKS, sizeof(*pams_scan_tasks), GFP_KERNEL);
	if (!pams_walk_buf || !pams_scan_tasks) {
		ret = -ENOMEM;
		goto err_free;
	}

	ret = sysfs_create_group(mm_kobj, &pams_attr_group);
	if (ret)
		goto err_free;

	atomic_set(&pams_stopping, 0);
	pams_refresh_caps_now();

	pams_s_kthread = kthread_create(pams_s_main, NULL, "pams-sd");
	if (IS_ERR(pams_s_kthread)) {
		ret = PTR_ERR(pams_s_kthread);
		pams_s_kthread = NULL;
		goto err_sysfs;
	}
#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
	pams_pf_kthread = kthread_create(pams_pf_main, NULL, "pams-pfd");
	if (IS_ERR(pams_pf_kthread)) {
		ret = PTR_ERR(pams_pf_kthread);
		pams_pf_kthread = NULL;
		goto err_cleanup_threads;
	}
#endif
	pams_sample_kthread = kthread_create(pams_sample_main, NULL, "pamsd");
	if (IS_ERR(pams_sample_kthread)) {
		ret = PTR_ERR(pams_sample_kthread);
		pams_sample_kthread = NULL;
		goto err_cleanup_threads;
	}

	/* Publish init_done AFTER all thread pointers are assigned. */
	smp_wmb();
	atomic_set(&pams_init_done, 1);

	wake_up_process(pams_s_kthread);
#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
	wake_up_process(pams_pf_kthread);
#endif
	wake_up_process(pams_sample_kthread);

	pr_info("PAMS v7.2: initialized (mode=%s, enabled=1, prefetch=%d), sysfs /sys/kernel/mm/pams\n",
		pams_mode_names[pams_get_mode() & 3],
		IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH));
	return 0;

err_cleanup_threads:
	atomic_set(&pams_stopping, 1);
#if IS_ENABLED(CONFIG_ZRAM_PAMS_PREFETCH)
	if (pams_pf_kthread) {
		kthread_stop(pams_pf_kthread);
		pams_pf_kthread = NULL;
	}
#endif
	if (pams_s_kthread) {
		kthread_stop(pams_s_kthread);
		pams_s_kthread = NULL;
	}
err_sysfs:
	sysfs_remove_group(mm_kobj, &pams_attr_group);
err_free:
	kfree(pams_walk_buf);
	pams_walk_buf = NULL;
	kfree(pams_scan_tasks);
	pams_scan_tasks = NULL;
	return ret;
}

/* Builtin initcall only (CONFIG_ZRAM_PAMS is bool). */
late_initcall(pams_init);
