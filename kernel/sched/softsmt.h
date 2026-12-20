/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _KERNEL_SCHED_SOFTSMT_H
#define _KERNEL_SCHED_SOFTSMT_H

#include <linux/types.h>
#include <linux/init.h>

struct rq;
struct task_struct;
struct cfs_rq;
struct sched_entity;

/* Number of logical cores abstracted out of one physical core. */
#define SOFTSMT_SIBLINGS	2

/* task_struct::softsmt_flags */
#define SOFTSMT_F_PINNED	0x01	/* lane explicitly set from sysfs */
#define SOFTSMT_F_ASSIGNED	0x02	/* lane already chosen */
#define SOFTSMT_F_QUEUED	0x04	/* counted on a lane right now */
#define SOFTSMT_F_COOLING	0x08	/* migrated recently: damp further moves */

#ifdef CONFIG_SOFTSMT

void __init softsmt_init(void);
int softsmt_active(void);
void softsmt_task_init(struct task_struct *p);

/*
 * Lane accounting.  Called from enqueue_entity() / dequeue_entity() at the
 * exact point where the kernel flips sched_entity::on_rq, so the per-lane
 * counters can never drift away from the runqueue.
 */
void softsmt_on_enqueue(struct cfs_rq *cfs_rq, struct sched_entity *se);
void softsmt_on_dequeue(struct cfs_rq *cfs_rq, struct sched_entity *se);

struct sched_entity *softsmt_pick_entity(struct rq *rq,
					 struct cfs_rq *cfs_rq,
					 struct sched_entity *se);
void softsmt_tick(struct rq *rq, struct task_struct *curr);

/*
 * Migration damping.  softsmt_mark_migrated() is called from
 * migrate_task_rq_fair(); softsmt_migration_damp() from can_migrate_task()
 * and returns true when the task should stay where it is.
 */
void softsmt_mark_migrated(struct task_struct *p);
bool softsmt_migration_damp(struct task_struct *p, struct rq *src_rq,
			    unsigned int active_lb);

/*
 * Efficiency-core bias.  Takes the utilisation the kernel would report for
 * @dst_cpu and returns it inflated so that big cores look busier than they
 * are.  Returns @util unchanged for efficiency-class cores (and for a
 * symmetric topology, where the bias is a no-op by construction).
 */
unsigned long softsmt_balance_bias(int dst_cpu, unsigned long util);

/*
 * Adaptive slice: the lane rotation period as a function of runqueue depth.
 */
u64 softsmt_adapt_slice(unsigned int nr_queued);

#else /* !CONFIG_SOFTSMT */

static inline void softsmt_init(void)
{
}

static inline int softsmt_active(void)
{
	return 0;
}

static inline void softsmt_task_init(struct task_struct *p)
{
}

static inline void softsmt_on_enqueue(struct cfs_rq *cfs_rq,
				      struct sched_entity *se)
{
}

static inline void softsmt_on_dequeue(struct cfs_rq *cfs_rq,
				      struct sched_entity *se)
{
}

static inline struct sched_entity *softsmt_pick_entity(struct rq *rq,
						       struct cfs_rq *cfs_rq,
						       struct sched_entity *se)
{
	return se;
}

static inline void softsmt_tick(struct rq *rq, struct task_struct *curr)
{
}

static inline void softsmt_mark_migrated(struct task_struct *p)
{
}

static inline bool softsmt_migration_damp(struct task_struct *p,
					  struct rq *src_rq,
					  unsigned int active_lb)
{
	return false;
}

static inline unsigned long softsmt_balance_bias(int dst_cpu,
						 unsigned long util)
{
	return util;
}

static inline u64 softsmt_adapt_slice(unsigned int nr_queued)
{
	return 0;
}

#endif /* CONFIG_SOFTSMT */
#endif /* _KERNEL_SCHED_SOFTSMT_H */
