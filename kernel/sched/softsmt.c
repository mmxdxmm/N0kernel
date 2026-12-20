// SPDX-License-Identifier: GPL-2.0
/*
 * SoftSMT 1.0.3 - software symmetric multithreading + scheduler tuning.
 *
 * One physical core is abstracted as two logical cores ("siblings" /
 * "lanes").  Tasks are assigned to a lane and the two lanes are time
 * multiplexed over the single physical runqueue by an arbiter:
 *
 *  - The EEVDF pick is filtered so that, as long as the currently
 *    active lane has eligible work, only entities of that lane are
 *    returned.  Each logical core therefore gets its own apparent
 *    scheduling stream on top of one physical core.
 *
 *  - A pinned hrtimer marks a rotation and the filter completes it at the
 *    next pick, so the decision is taken *once*, with full knowledge of
 *    what both lanes can actually run.
 *
 *  - The arbiter is work conserving: if the active lane has nothing
 *    runnable, the other lane is served immediately.  The physical CPU
 *    can only go idle when both logical cores are empty.
 *
 *  - cpufreq / cpuidle / load balancing keep seeing the single physical
 *    runqueue, so no aggregation layer is required.
 *
 * This is a scheduling isolation / logical-core abstraction experiment.
 * It does not create additional execution resources and therefore does
 * not promise any throughput gain.
 *
 * What 1.0.2 fixed (see CHANGELOG.md for the numbers)
 * ---------------------------------------------------------------------
 *  1. The efficiency-core bias never fired: it required
 *     capacity > SCHED_CAPACITY_SCALE, which no CPU can satisfy (the
 *     normalized capacity tops out *at* 1024).  The bias is now derived
 *     from the capacities the kernel itself reports, so nothing is hard
 *     coded and any big.LITTLE (or symmetric) topology works.
 *  2. The O(1) lane accounting drifted: the dequeue hook ran before the
 *     delayed-dequeue decision, so a dequeue that was *postponed* still
 *     decremented the counter, and the "expected" count double counted
 *     the running task.  The counters now change exactly where the
 *     kernel flips sched_entity::on_rq, and the sanity check compares
 *     against cfs_rq::nr_queued directly.
 *  3. The rotation period was wrong: the shift table was indexed one slot
 *     off (a single runnable entity kept the base 4 ms slice instead of
 *     stretching to 64 ms), the tick and the hrtimer both rotated
 *     independently, and a stale counter made every pick look like
 *     "active lane is empty" so every pick performed a steal.  Rotation
 *     is now requested by the timer only when the sibling lane has work,
 *     and it is executed by the pick filter.
 *
 * Branch-free hot path
 * --------------------
 * Everything on the scheduling hot path (enqueue, dequeue, pick, tick)
 * is written with masks, small table lookups and conditional selects
 * instead of data dependent branches.  See the softsmt_sel_* helpers.
 */
#include <linux/sched.h>
#include <linux/hrtimer.h>
#include <linux/percpu.h>
#include <linux/cpumask.h>
#include <linux/rbtree.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/init.h>
#include <linux/spinlock.h>
#include <linux/ktime.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include "sched.h"
#include "softsmt.h"

/*
 * entity_eligible() is declared in sched.h only inside the
 * CONFIG_SCHED_WALT block in some trees, so redeclare it here to keep
 * SoftSMT buildable with WALT disabled (cmi_defconfig).  A duplicate
 * declaration with an identical prototype is harmless.
 */
extern int entity_eligible(struct cfs_rq *cfs_rq, struct sched_entity *se);

static int softsmt_enabled __read_mostly = 1;
static int softsmt_ready __read_mostly;
static u64 softsmt_slice_ns __read_mostly = 4ULL * NSEC_PER_MSEC;

/* --- tunables (all adjustable at runtime via /sys/kernel/softsmt) --- */
static int softsmt_damp_enabled __read_mostly = 1;
static u64 softsmt_damp_ns __read_mostly = 8ULL * NSEC_PER_MSEC;
static int softsmt_bias_enabled __read_mostly = 1;
static unsigned int softsmt_bias_pct __read_mostly = 12;
static int softsmt_adaptive __read_mostly = 1;

struct softsmt_cpu {
	struct hrtimer	timer;
	unsigned char	active;		/* currently served lane */
	unsigned char	timer_armed;
	unsigned char	timer_ready;
	unsigned char	rr;		/* round-robin tie breaker */
	unsigned char	want_rotate;	/* timer asked for a lane flip */
	unsigned int	nr[SOFTSMT_SIBLINGS];	/* task entities queued per lane */
	unsigned int	nr_grp;		/* group entities, no lane of their own */
	u64		slice_start;
	u64		last_account;
	u64		switches;	/* lane flips performed */
	u64		steal;		/* flips caused by an idle active lane */
	u64		runtime[SOFTSMT_SIBLINGS];
	unsigned int	walks;		/* slow-path rbtree recounts */
	u64		checks;		/* accounting comparisons performed */
	unsigned long	damper_hits;	/* migrations this CPU refused */
	unsigned long	bias_hits;	/* balance decisions biased */
};

static DEFINE_PER_CPU(struct softsmt_cpu, softsmt_pcpu);

static inline struct softsmt_cpu *softsmt_sc(struct rq *rq)
{
	return per_cpu_ptr(&softsmt_pcpu, cpu_of(rq));
}

int softsmt_active(void)
{
	/* Bitwise AND: two predictable loads, no short-circuit branch. */
	return (READ_ONCE(softsmt_ready) != 0) & (READ_ONCE(softsmt_enabled) != 0);
}

/*
 * Lane of a task entity.  Only ever called on task entities: the
 * CONFIG_FAIR_GROUP_SCHED check is done by the caller, and with
 * FAIR_GROUP_SCHED=n every entity in rq->cfs is a task, so this
 * compiles down to a single masked load.
 */
static inline unsigned int softsmt_lane_of(const struct sched_entity *se)
{
	const struct task_struct *p = container_of(se, struct task_struct, se);

	return READ_ONCE(p->softsmt_sibling) & 1;
}

static inline unsigned int softsmt_task_lane(const struct task_struct *p)
{
	return READ_ONCE(p->softsmt_sibling) & 1;
}

/*
 * Mask based selects.
 *
 * A plain ternary on a data dependent condition is allowed to become a
 * branch, and clang does exactly that in the pick loop.  These helpers
 * compute the result arithmetically from a full width mask instead, so
 * the hot paths stay branch-free by construction.
 */
static inline struct sched_entity *softsmt_sel_se(struct sched_entity *a,
						  struct sched_entity *b,
						  unsigned int take_a)
{
	uintptr_t mask = -(uintptr_t)(take_a != 0);

	return (struct sched_entity *)(((uintptr_t)a & mask) |
				       ((uintptr_t)b & ~mask));
}

static inline u64 softsmt_sel_u64(u64 a, u64 b, unsigned int take_a)
{
	u64 mask = -(u64)(take_a != 0);

	return (a & mask) | (b & ~mask);
}

static inline unsigned int softsmt_sel_uint(unsigned int a, unsigned int b,
					    unsigned int take_a)
{
	unsigned int mask = -(unsigned int)(take_a != 0);

	return (a & mask) | (b & ~mask);
}

/* ------------------------------------------------------------------ */
/* Lane accounting                                                     */
/*                                                                     */
/* The counters are maintained exactly where the scheduler flips        */
/* sched_entity::on_rq.  That is the only place where "is this entity   */
/* queued" changes, so the sum of nr[] tracks cfs_rq::nr_queued without */
/* drift - including the deferred ("delayed") dequeue case, which never */
/* reaches the on_rq = 0 assignment and therefore must not be counted   */
/* as a dequeue here.                                                   */
/* ------------------------------------------------------------------ */

static noinline void __maybe_unused
softsmt_recount(struct rq *rq, struct softsmt_cpu *sc)
{
	struct cfs_rq *cfs_rq = &rq->cfs;
	const struct sched_entity *curr = cfs_rq->curr;
	struct rb_node *node;
	unsigned int cnt[SOFTSMT_SIBLINGS] = { 0, 0 };
	unsigned int grp = 0;

	if (curr) {
		if (entity_is_task(curr)) {
			unsigned int lane = softsmt_lane_of(curr);

			cnt[lane] += (unsigned int)(curr->on_rq != 0);
		} else {
			grp += (unsigned int)(curr->on_rq != 0);
		}
	}

	for (node = rb_first_cached(&cfs_rq->tasks_timeline); node;
	     node = rb_next(node)) {
		const struct sched_entity *e;

		e = rb_entry(node, struct sched_entity, run_node);
		if (entity_is_task(e))
			cnt[softsmt_lane_of(e)]++;
		else
			grp++;
	}

	sc->nr[0] = cnt[0];
	sc->nr[1] = cnt[1];
	sc->nr_grp = grp;
	sc->walks++;
}

static void softsmt_arm(struct rq *rq, struct softsmt_cpu *sc,
			unsigned int force)
{
	/* Boundary guards: not initialised, wrong CPU, already armed. */
	if (!sc->timer_ready || cpu_of(rq) != smp_processor_id())
		return;
	if (!force && sc->timer_armed)
		return;

	/*
	 * Nothing to rotate to: keep the timer stopped so an idle core is
	 * not woken up once per slice for a lane flip that cannot happen.
	 * The sibling lane enqueues through softsmt_on_enqueue(), which
	 * arms the timer again.
	 */
	if (!sc->nr[(sc->active & 1) ^ 1]) {
		sc->timer_armed = 0;
		return;
	}

	hrtimer_start(&sc->timer,
		      ns_to_ktime(softsmt_adapt_slice(rq->cfs.nr_queued)),
		      HRTIMER_MODE_REL_PINNED);
	sc->timer_armed = 1;
	if (!sc->slice_start)
		sc->slice_start = rq_clock(rq);
}

void softsmt_task_init(struct task_struct *p)
{
	/* Lane is inherited from the parent through dup_task_struct(). */
	p->softsmt_flags &= ~(SOFTSMT_F_ASSIGNED | SOFTSMT_F_QUEUED |
			      SOFTSMT_F_COOLING);
}

/*
 * Called from enqueue_entity() right after se->on_rq is set, i.e. once
 * per real enqueue and never for the deferred requeue path.
 *
 * Lane selection is branch-free:
 *   tie  -> round-robin bit (and only then is rr advanced)
 *   else -> the lane with fewer entities
 * A pinned task keeps its lane; both cases are merged with a select.
 */
void softsmt_on_enqueue(struct cfs_rq *cfs_rq, struct sched_entity *se)
{
	struct softsmt_cpu *sc;
	struct task_struct *p;
	struct rq *rq;
	unsigned int flags, n0, n1, tie, r, auto_lane, lane;

	if (!softsmt_active())
		return;

	rq = rq_of(cfs_rq);
	if (cfs_rq != &rq->cfs)
		return;
	sc = softsmt_sc(rq);

	/*
	 * Group entities have no lane of their own: they exist only because
	 * a cpu cgroup is active, and they sit in the same rbtree as the
	 * tasks do.  They are counted separately so that
	 *
	 *     nr[0] + nr[1] + nr_grp == cfs_rq->nr_queued
	 *
	 * holds whether or not group scheduling is compiled in.
	 */
	if (!entity_is_task(se)) {
		sc->nr_grp++;
		return;
	}

	p = container_of(se, struct task_struct, se);
	flags = READ_ONCE(p->softsmt_flags);

	/* Guard: already accounted (must not happen, keeps it idempotent). */
	if (flags & SOFTSMT_F_QUEUED)
		return;

	n0 = sc->nr[0];
	n1 = sc->nr[1];
	tie = (unsigned int)(n0 == n1);

	r = sc->rr;
	sc->rr = (unsigned char)(r + tie);		/* advance only on a tie */

	auto_lane = softsmt_sel_uint(r & 1, (unsigned int)(n1 < n0), tie);
	lane = softsmt_sel_uint(softsmt_task_lane(p), auto_lane,
				flags & SOFTSMT_F_PINNED);

	WRITE_ONCE(p->softsmt_sibling, (unsigned char)lane);
	WRITE_ONCE(p->softsmt_flags,
		   flags | SOFTSMT_F_QUEUED | SOFTSMT_F_ASSIGNED);
	sc->nr[lane]++;

	softsmt_arm(rq, sc, 0);
}

/*
 * Called from dequeue_entity() right after se->on_rq is cleared.  A
 * dequeue that the kernel decides to postpone (DELAY_DEQUEUE) never
 * reaches that point, which is exactly what keeps the accounting sane.
 */
void softsmt_on_dequeue(struct cfs_rq *cfs_rq, struct sched_entity *se)
{
	struct softsmt_cpu *sc;
	struct task_struct *p;
	struct rq *rq;
	unsigned int lane, flags, queued, n;

	if (!softsmt_active())
		return;

	rq = rq_of(cfs_rq);
	if (cfs_rq != &rq->cfs)
		return;
	sc = softsmt_sc(rq);

	if (!entity_is_task(se)) {
		unsigned int g = sc->nr_grp;

		sc->nr_grp = g - (unsigned int)(g != 0);
		return;
	}

	p = container_of(se, struct task_struct, se);
	lane = softsmt_task_lane(p);
	flags = READ_ONCE(p->softsmt_flags);
	queued = (flags & SOFTSMT_F_QUEUED) != 0;
	n = sc->nr[lane];

	WRITE_ONCE(p->softsmt_flags, flags & ~SOFTSMT_F_QUEUED);
	sc->nr[lane] = n - (queued & (unsigned int)(n != 0));
}

/*
 * Called from pick_next_entity() with rq->lock held.  @se is the EEVDF
 * choice; the returned entity is that choice restricted to the lane we
 * are serving.
 *
 * Both lanes are handled by indexing a 2-entry candidate array with the
 * lane number.  "No candidate yet" is a stack sentinel whose deadline is
 * ~0ULL, which removes every NULL test from the loop:
 *
 *   better = (c == &sentinel) | (deadline(e) < deadline(c))
 *   cand[lane] = better ? e : c
 *
 * sched_delayed and eligibility are folded into the same mask, so the
 * loop body is straight-line code.
 *
 * Rotation is decided here and nowhere else, because only here is the
 * full picture available: a flip is performed when the active lane has
 * no selectable entity (work conserving) or when the timer asked for one
 * and both lanes can actually contribute.
 */
struct sched_entity *softsmt_pick_entity(struct rq *rq,
					 struct cfs_rq *cfs_rq,
					 struct sched_entity *se)
{
	struct softsmt_cpu *sc;
	struct sched_entity sentinel;
	struct sched_entity *cand[SOFTSMT_SIBLINGS];
	struct sched_entity *curr, *result, *pick_other;
	unsigned int active, other, lane, keep, better;
	unsigned int ca, co, steal, rot, do_switch, want;
	struct rb_node *node;

	/* Guards: nothing to pick, feature off, or a nested cfs_rq. */
	if (!se || !softsmt_active() || cfs_rq != &rq->cfs)
		return se;

	sc = softsmt_sc(rq);
	active = sc->active & 1;
	other = active ^ 1;

	sentinel.deadline = ~0ULL;
	cand[0] = &sentinel;
	cand[1] = &sentinel;

	curr = cfs_rq->curr;
	if (curr) {
#ifdef CONFIG_FAIR_GROUP_SCHED
		if (!entity_is_task(curr))
			return se;	/* group entity: defer to EEVDF */
#endif
		lane = softsmt_lane_of(curr);
		keep = (unsigned int)(curr->on_rq != 0);
		keep &= (unsigned int)(entity_eligible(cfs_rq, curr) != 0);
		cand[lane] = softsmt_sel_se(curr, cand[lane], keep);
	}

	for (node = rb_first_cached(&cfs_rq->tasks_timeline); node;
	     node = rb_next(node)) {
		struct sched_entity *e, *c;

		e = rb_entry(node, struct sched_entity, run_node);
#ifdef CONFIG_FAIR_GROUP_SCHED
		if (!entity_is_task(e))
			return se;	/* group entity: defer to EEVDF */
#endif
		lane = softsmt_lane_of(e);

		/* Delayed entities are not selectable. */
		keep = (unsigned int)(e->sched_delayed == 0);
		keep &= (unsigned int)(entity_eligible(cfs_rq, e) != 0);

		c = cand[lane];
		better = (unsigned int)(c == &sentinel) |
			 (unsigned int)((s64)(e->deadline - c->deadline) < 0);
		better &= keep;
		cand[lane] = softsmt_sel_se(e, c, better);
	}

	/*
	 * The incremental counters must agree with the runqueue.
	 *
	 * cfs_rq::nr_queued counts every sched_entity on this cfs_rq,
	 * task entities and group entities alike.  nr[0] and nr[1] hold
	 * the lane-tagged task entities; nr_grp holds the group entities,
	 * which have no lane of their own.  The two together are exactly
	 * nr_queued, with or without CONFIG_FAIR_GROUP_SCHED, so the
	 * comparison is meaningful in both configurations.
	 *
	 * sc->checks counts how often this comparison ran: it is the
	 * proof that the sanity check is actually alive (a zero there
	 * would mean the check was compiled out, not that it passed).
	 *
	 * softsmt_recount() is the safety net for the cases the counters
	 * cannot see (feature toggled on while tasks were already queued,
	 * CPU hotplug, a throttled cfs_rq, ...).
	 */
	sc->checks++;
	if (sc->nr[0] + sc->nr[1] + sc->nr_grp != cfs_rq->nr_queued)
		softsmt_recount(rq, sc);

	ca = (unsigned int)(cand[active] != &sentinel);
	co = (unsigned int)(cand[other] != &sentinel);

	/* Active logical core idle -> serve the sibling right away. */
	steal = (ca ^ 1) & co;

	/* Timer requested a slice boundary: honour it when both lanes
	 * have something to run.  Consumed unconditionally. */
	want = sc->want_rotate;
	sc->want_rotate = 0;
	rot = want & ca & co;

	do_switch = steal | rot;

	sc->active = (unsigned char)(active ^ do_switch);
	sc->switches += do_switch;
	sc->steal += steal;
	sc->slice_start = softsmt_sel_u64(rq_clock(rq), sc->slice_start,
					  do_switch);

	pick_other = softsmt_sel_se(cand[other], se, co);
	result = softsmt_sel_se(cand[active], se, ca);
	result = softsmt_sel_se(pick_other, result, do_switch);

	/*
	 * A flip starts a fresh slice, so the next boundary is measured from
	 * now; without a flip the timer keeps counting down to the boundary
	 * it was armed for.
	 */
	softsmt_arm(rq, sc, do_switch);
	return result;
}

/*
 * Optimisation D: adaptive slice.
 *
 * A single runnable entity means there is nothing to interleave, so the
 * rotation period is stretched to its maximum - and with the sibling
 * lane empty the timer is stopped entirely (see softsmt_arm()).  As soon
 * as there is real competition the base slice is used again so latency
 * does not suffer.
 *
 * shift[] is indexed by min(nr_queued, 4); the 1.0.1 table was off by
 * one slot, which is why a single runnable task kept rotating every
 * 4 ms (hundreds of flips per second with nothing to rotate to).
 */
u64 softsmt_adapt_slice(unsigned int nr_queued)
{
	static const u8 shift[5] = { 4, 4, 1, 0, 0 };
	unsigned int idx = (nr_queued > 4) ? 4 : nr_queued;
	u64 base = READ_ONCE(softsmt_slice_ns);

	if (!READ_ONCE(softsmt_adaptive))
		return base;

	return base << shift[idx];
}

static enum hrtimer_restart softsmt_timer_fn(struct hrtimer *timer)
{
	struct softsmt_cpu *sc = container_of(timer, struct softsmt_cpu, timer);
	struct rq *rq = cpu_rq(smp_processor_id());
	struct rq_flags rf;
	unsigned int restart;
	u64 slice;

	rq_lock(rq, &rf);
	update_rq_clock(rq);

	/*
	 * Only keep the timer alive while the sibling lane has queued work:
	 * a slice boundary that cannot flip anything is a wasted wakeup.
	 * The timer is armed again from softsmt_on_enqueue() as soon as the
	 * sibling lane becomes busy.
	 */
	restart = (unsigned int)(softsmt_active() &&
				 rq->cfs.nr_queued &&
				 sc->nr[(sc->active & 1) ^ 1]);
	sc->want_rotate |= (unsigned char)restart;
	if (restart)
		resched_curr(rq);
	sc->timer_armed = (unsigned char)restart;
	slice = softsmt_adapt_slice(rq->cfs.nr_queued);

	rq_unlock(rq, &rf);

	if (!restart)
		return HRTIMER_NORESTART;

	hrtimer_forward_now(timer, ns_to_ktime(slice));
	return HRTIMER_RESTART;
}

/*
 * Called from task_tick_fair() with rq->lock held.  Accounts per-lane
 * runtime and, only if the hrtimer is unavailable on this platform,
 * performs the rotation itself.
 *
 * The 1.0.1 code rotated from both the tick and the hrtimer at the same
 * time; with HZ=250 and a 4 ms slice that alone doubled the flip rate
 * and made the two mechanisms fight over the slice boundary.
 */
void softsmt_tick(struct rq *rq, struct task_struct *curr)
{
	struct softsmt_cpu *sc = softsmt_sc(rq);
	unsigned int lane, rotate, valid, expired;
	u64 now, delta, start, slice;

	/* Guards: feature off, no current task, or empty runqueue. */
	if (!softsmt_active() || !curr || !rq->cfs.nr_queued)
		return;

	now = rq_clock(rq);
	lane = softsmt_task_lane(curr);

	delta = now - sc->last_account;		/* wraps cleanly */
	valid = (unsigned int)(sc->last_account != 0) &
		(unsigned int)(now > sc->last_account);
	sc->runtime[lane] += softsmt_sel_u64(delta, 0, valid);
	sc->last_account = now;

	/* The hrtimer owns the slice boundary whenever it is available. */
	if (sc->timer_ready)
		return;

	slice = softsmt_adapt_slice(rq->cfs.nr_queued);
	start = softsmt_sel_u64(sc->slice_start, now,
				(unsigned int)(sc->slice_start != 0));
	expired = (unsigned int)((now - start) >= slice);
	rotate = expired & (unsigned int)(sc->nr[(sc->active & 1) ^ 1] != 0);

	sc->active = (unsigned char)(sc->active ^ rotate);
	sc->switches += rotate;
	sc->slice_start = softsmt_sel_u64(now, start, expired);

	if (rotate)
		resched_curr(rq);
}

/*
 * Optimisation A, part 2: flag a task that has just migrated.
 *
 * Called from migrate_task_rq_fair() with the task's rq lock held.
 * SOFTSMT_F_COOLING is cleared by softsmt_migration_damp() itself once
 * the damping window has passed, so this only ever needs to set it.
 */
void softsmt_mark_migrated(struct task_struct *p)
{
	if (!softsmt_active())
		return;

	WRITE_ONCE(p->softsmt_flags,
		   READ_ONCE(p->softsmt_flags) | SOFTSMT_F_COOLING);
}

/*
 * Optimisation A: migration damping.
 *
 * Called from can_migrate_task() in fair.c.  A task that migrated
 * recently has a cold L1/L2 on its new CPU; moving it again right away
 * throws away whatever it managed to warm up.  Returning true asks the
 * balancer to leave it alone.
 *
 * @src_rq    - runqueue the task currently sits on (its lock is held)
 * @active_lb - true for an active balance, which must never be blocked
 *
 * The check is deliberately cheap: one flag test and one subtraction.
 * It never overrides a hard requirement (the caller has already
 * rejected pinned / running / affinity-violating tasks).
 */
bool softsmt_migration_damp(struct task_struct *p, struct rq *src_rq,
			    unsigned int active_lb)
{
	struct softsmt_cpu *sc;
	unsigned int flags = READ_ONCE(p->softsmt_flags);
	u64 now, last;

	if (!softsmt_active() || !READ_ONCE(softsmt_damp_enabled))
		return false;
	if (!(flags & SOFTSMT_F_COOLING))
		return false;
	if (active_lb)
		return false;	/* an active balance must not be blocked */

	now = rq_clock_task(src_rq);
	last = READ_ONCE(p->se.exec_start);
	if (now <= last)
		return false;

	if (now - last >= READ_ONCE(softsmt_damp_ns)) {
		/* Window elapsed: the cache has warmed up, stop damping. */
		WRITE_ONCE(p->softsmt_flags, flags & ~SOFTSMT_F_COOLING);
		return false;
	}

	sc = softsmt_sc(src_rq);
	sc->damper_hits++;
	return true;
}

/*
 * Optimisation B: efficiency-core bias.
 *
 * On a big.LITTLE part such as the 865 (4x A55 + 3x A77 + 1x prime A77)
 * the balancer treats all cores as interchangeable capacity buckets.  A
 * background task that would sit comfortably on an A55 drifts onto an
 * A77, and every one of those drifts costs both energy (an A77 doing the
 * same work draws far more power) and big-core capacity that latency
 * sensitive work needs.
 *
 * How it is done: the utilisation reported for a big core is inflated by
 * a percentage before the balancer's group maths sees it.  A big core
 * therefore looks busier than it is, which has both effects we want:
 * it pulls fewer tasks, and if it is the busiest group it pushes tasks
 * away towards the little cores.
 *
 * 1.0.2: the "is this a big core?" test is derived from the capacities
 * the kernel itself reports (arch_scale_cpu_capacity), never from a hard
 * coded constant.  The 1.0.1 test `cap > SCHED_CAPACITY_SCALE` could
 * never be true - normalize_cpu_scale() tops out *at* 1024 - so the bias
 * was always zero.  Now:
 *
 *     penalty% = bias_pct * (cap - cap_min) / (cap_max - cap_min)
 *
 * which is 0 on the A55s, 79% of bias_pct on the A77s and 100% of
 * bias_pct on the prime core for a 865 (284 / 870 / 1024), and exactly 0
 * on a symmetric system (cap_min == cap_max).  Nothing is hard coded, so
 * the same binary works on any topology the DT describes.
 *
 * The value is a percentage of the *reported utilisation*, so it can
 * never make a core unusable: an idle big core still reads 0 (12% of
 * nothing is nothing) and a fully loaded one is capped at its capacity.
 */
static unsigned int softsmt_core_penalty_pct(int cpu)
{
	unsigned long cap = arch_scale_cpu_capacity(cpu);
	unsigned long lo = ~0UL, hi = 0;
	unsigned int pct;
	int c;

	for_each_possible_cpu(c) {
		unsigned long v = arch_scale_cpu_capacity(c);

		if (v < lo)
			lo = v;
		if (v > hi)
			hi = v;
	}

	if (hi <= lo)		/* symmetric part: nothing to bias */
		return 0;
	if (cap <= lo)		/* efficiency core: never bias */
		return 0;

	pct = (unsigned int)((cap - lo) * READ_ONCE(softsmt_bias_pct) /
			     (hi - lo));

	return pct;
}

unsigned long softsmt_balance_bias(int dst_cpu, unsigned long util)
{
	struct softsmt_cpu *sc;
	unsigned long cap, bias;
	unsigned int pct;

	if (!softsmt_active() || !READ_ONCE(softsmt_bias_enabled))
		return util;

	pct = softsmt_core_penalty_pct(dst_cpu);
	if (!pct)
		return util;

	bias = util * pct / 100;
	if (!bias)
		return util;	/* nothing running there: nothing to inflate */

	cap = arch_scale_cpu_capacity(dst_cpu);
	if (util + bias > cap)
		util = cap;
	else
		util += bias;

	sc = softsmt_sc(cpu_rq(dst_cpu));
	sc->bias_hits++;
	return util;
}

/* ------------------------------------------------------------------ */
/* sysfs interface: /sys/kernel/softsmt/                               */
/*                                                                     */
/* One file per tunable, which is the standard kernel convention:      */
/*   ls /sys/kernel/softsmt/      lists every knob                     */
/*   cat <knob>                   reads it                             */
/*   echo <val> > <knob>          writes it                           */
/* ------------------------------------------------------------------ */

static struct kobject *softsmt_kobj;

/* ---------------- master switch ---------------- */

static ssize_t enable_show(struct kobject *k, struct kobj_attribute *a,
			   char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(softsmt_enabled));
}

static ssize_t enable_store(struct kobject *k, struct kobj_attribute *a,
			    const char *buf, size_t count)
{
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;
	WRITE_ONCE(softsmt_enabled, val ? 1 : 0);
	return count;
}

/* ---------------- slice (lane rotation period) ---------------- */

static ssize_t slice_ns_show(struct kobject *k, struct kobj_attribute *a,
			     char *buf)
{
	return sysfs_emit(buf, "%llu\n", READ_ONCE(softsmt_slice_ns));
}

static ssize_t slice_ns_store(struct kobject *k, struct kobj_attribute *a,
			      const char *buf, size_t count)
{
	unsigned long long val;

	if (kstrtoull(buf, 10, &val))
		return -EINVAL;
	if (val < 100000ULL || val > 100000000ULL)
		return -EINVAL;
	WRITE_ONCE(softsmt_slice_ns, val);
	return count;
}

/* ---------------- D: adaptive slice ---------------- */

static ssize_t adaptive_show(struct kobject *k, struct kobj_attribute *a,
			     char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(softsmt_adaptive));
}

static ssize_t adaptive_store(struct kobject *k, struct kobj_attribute *a,
			      const char *buf, size_t count)
{
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;
	WRITE_ONCE(softsmt_adaptive, val ? 1 : 0);
	return count;
}

/* ---------------- A: migration damping ---------------- */

static ssize_t damp_show(struct kobject *k, struct kobj_attribute *a,
			 char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(softsmt_damp_enabled));
}

static ssize_t damp_store(struct kobject *k, struct kobj_attribute *a,
			  const char *buf, size_t count)
{
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;
	WRITE_ONCE(softsmt_damp_enabled, val ? 1 : 0);
	return count;
}

static ssize_t damp_ns_show(struct kobject *k, struct kobj_attribute *a,
			    char *buf)
{
	return sysfs_emit(buf, "%llu\n", READ_ONCE(softsmt_damp_ns));
}

static ssize_t damp_ns_store(struct kobject *k, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	unsigned long long val;

	if (kstrtoull(buf, 10, &val))
		return -EINVAL;
	if (val < 500000ULL || val > 100000000ULL)
		return -EINVAL;
	WRITE_ONCE(softsmt_damp_ns, val);
	return count;
}

/* ---------------- B: efficiency-core bias ---------------- */

static ssize_t bias_show(struct kobject *k, struct kobj_attribute *a,
			 char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(softsmt_bias_enabled));
}

static ssize_t bias_store(struct kobject *k, struct kobj_attribute *a,
			  const char *buf, size_t count)
{
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;
	WRITE_ONCE(softsmt_bias_enabled, val ? 1 : 0);
	return count;
}

static ssize_t bias_pct_show(struct kobject *k, struct kobj_attribute *a,
			     char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(softsmt_bias_pct));
}

static ssize_t bias_pct_store(struct kobject *k, struct kobj_attribute *a,
			      const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	if (val > 50)
		return -EINVAL;
	WRITE_ONCE(softsmt_bias_pct, val);
	return count;
}

/* ---------------- version ---------------- */

static ssize_t version_show(struct kobject *k, struct kobj_attribute *a,
			    char *buf)
{
	return sysfs_emit(buf, "1.0.3\n");
}

/* ---------------- capacities as the kernel sees them ---------------- */

static ssize_t caps_show(struct kobject *k, struct kobj_attribute *a,
			 char *buf)
{
	int cpu, len = 0;

	len += sysfs_emit_at(buf, len, "cpu capacity bias_pct\n");

	for_each_online_cpu(cpu) {
		len += sysfs_emit_at(buf, len, "%d %lu %u\n", cpu,
				     arch_scale_cpu_capacity(cpu),
				     softsmt_core_penalty_pct(cpu));
		if (len >= PAGE_SIZE - 64)
			break;		/* buffer full: keep output bounded */
	}

	return len;
}

/* ---------------- statistics ---------------- */

static ssize_t stats_show(struct kobject *k, struct kobj_attribute *a,
			  char *buf)
{
	int cpu, len = 0;

	len += sysfs_emit_at(buf, len, "active: %d\n", softsmt_active());
	len += sysfs_emit_at(buf, len, "siblings_per_core: %d\n",
			     SOFTSMT_SIBLINGS);
	len += sysfs_emit_at(buf, len,
			     "cpu active nr0 nr1 grp switches steal "
			     "runtime0_ms runtime1_ms walks checks damper bias\n");

	for_each_online_cpu(cpu) {
		struct softsmt_cpu *sc = per_cpu_ptr(&softsmt_pcpu, cpu);

		len += sysfs_emit_at(buf, len,
				     "%d %d %u %u %u %llu %llu %llu %llu %u %llu %lu %lu\n",
				     cpu, sc->active & 1, sc->nr[0], sc->nr[1],
				     sc->nr_grp,
				     sc->switches, sc->steal,
				     sc->runtime[0] / NSEC_PER_MSEC,
				     sc->runtime[1] / NSEC_PER_MSEC,
				     sc->walks, sc->checks,
				     sc->damper_hits, sc->bias_hits);
		if (len >= PAGE_SIZE - 128)
			break;		/* buffer full: keep the output bounded */
	}

	return len;
}

static ssize_t stats_reset_store(struct kobject *k, struct kobj_attribute *a,
				 const char *buf, size_t count)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct softsmt_cpu *sc = per_cpu_ptr(&softsmt_pcpu, cpu);

		sc->switches = 0;
		sc->steal = 0;
		sc->runtime[0] = 0;
		sc->runtime[1] = 0;
		sc->walks = 0;
		sc->checks = 0;
		sc->damper_hits = 0;
		sc->bias_hits = 0;
	}

	return count;
}

/* ---------------- assign a task to a lane ---------------- */

static ssize_t assign_store(struct kobject *k, struct kobj_attribute *a,
			    const char *buf, size_t count)
{
	unsigned int pid, lane;
	struct task_struct *p;
	unsigned long flags;

	if (sscanf(buf, "%u:%u", &pid, &lane) != 2)
		return -EINVAL;
	if (lane >= SOFTSMT_SIBLINGS)
		return -EINVAL;

	p = find_task_by_vpid(pid);
	if (!p)
		return -ESRCH;

	raw_spin_lock_irqsave(&p->pi_lock, flags);
	WRITE_ONCE(p->softsmt_sibling, (unsigned char)lane);
	p->softsmt_flags |= SOFTSMT_F_PINNED | SOFTSMT_F_ASSIGNED;
	raw_spin_unlock_irqrestore(&p->pi_lock, flags);

	return count;
}

/* ---------------- attribute group ---------------- */

static struct kobj_attribute softsmt_attr_enable =
	__ATTR_RW(enable);
static struct kobj_attribute softsmt_attr_slice_ns =
	__ATTR_RW(slice_ns);
static struct kobj_attribute softsmt_attr_adaptive =
	__ATTR_RW(adaptive);
static struct kobj_attribute softsmt_attr_damp =
	__ATTR_RW(damp);
static struct kobj_attribute softsmt_attr_damp_ns =
	__ATTR_RW(damp_ns);
static struct kobj_attribute softsmt_attr_bias =
	__ATTR_RW(bias);
static struct kobj_attribute softsmt_attr_bias_pct =
	__ATTR_RW(bias_pct);
static struct kobj_attribute softsmt_attr_version =
	__ATTR_RO(version);
static struct kobj_attribute softsmt_attr_caps =
	__ATTR_RO(caps);
static struct kobj_attribute softsmt_attr_stats =
	__ATTR_RO(stats);
static struct kobj_attribute softsmt_attr_stats_reset =
	__ATTR_WO(stats_reset);
static struct kobj_attribute softsmt_attr_assign =
	__ATTR_WO(assign);

static struct attribute *softsmt_attrs[] = {
	&softsmt_attr_enable.attr,
	&softsmt_attr_slice_ns.attr,
	&softsmt_attr_adaptive.attr,
	&softsmt_attr_damp.attr,
	&softsmt_attr_damp_ns.attr,
	&softsmt_attr_bias.attr,
	&softsmt_attr_bias_pct.attr,
	&softsmt_attr_version.attr,
	&softsmt_attr_caps.attr,
	&softsmt_attr_stats.attr,
	&softsmt_attr_stats_reset.attr,
	&softsmt_attr_assign.attr,
	NULL,
};

static const struct attribute_group softsmt_attr_group = {
	.attrs = softsmt_attrs,
};

/*
 * Called from sched_init() - arms the per-CPU hrtimers before any task
 * can be enqueued.
 */
void __init softsmt_init(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct softsmt_cpu *sc = per_cpu_ptr(&softsmt_pcpu, cpu);

		memset(sc, 0, sizeof(*sc));
		hrtimer_init(&sc->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED);
		sc->timer.function = softsmt_timer_fn;
		sc->timer_ready = 1;
	}

	WRITE_ONCE(softsmt_ready, 1);
}

static int __init softsmt_sysfs_init(void)
{
	int ret;

	softsmt_kobj = kobject_create_and_add("softsmt", kernel_kobj);
	if (!softsmt_kobj)
		return -ENOMEM;

	ret = sysfs_create_group(softsmt_kobj, &softsmt_attr_group);
	if (ret) {
		kobject_put(softsmt_kobj);
		softsmt_kobj = NULL;
		return ret;
	}

	return 0;
}
late_initcall(softsmt_sysfs_init);
