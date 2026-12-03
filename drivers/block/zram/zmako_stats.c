// SPDX-License-Identifier: GPL-2.0
/*
 * zmako_stats.c — P14/O6: per-cpu call counters + debugfs reader.
 * Count points mirror the userspace-verified shim (test/o6/):
 *   compress tail  -> compress_calls (+ incompressible_pages if dst_len >= PAGE_SIZE)
 *   decompress entry -> decompress_calls
 */
#include <linux/percpu.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include "zmako_stats.h"

#ifdef CONFIG_ZRAM_MEMORY_TRACKING

DEFINE_PER_CPU(struct zmako_backend_stats, zmako_pcpu_stats);
DEFINE_PER_CPU(struct zmako_backend_stats, zmako_h_pcpu_stats);

static void zmako_stats_sum(const struct zmako_backend_stats __percpu *pcpu,
			    struct zmako_backend_stats *sum)
{
	int cpu;

	memset(sum, 0, sizeof(*sum));
	for_each_possible_cpu(cpu) {
		const struct zmako_backend_stats *st = per_cpu_ptr(pcpu, cpu);

		sum->compress_calls += st->compress_calls;
		sum->decompress_calls += st->decompress_calls;
		sum->incompressible_pages += st->incompressible_pages;
	}
}

static int zmako_backend_stats_show(struct seq_file *s, void *unused)
{
	struct zmako_backend_stats sum;

	zmako_stats_sum(&zmako_pcpu_stats, &sum);
	seq_printf(s, "zmako compress_calls=%lu decompress_calls=%lu incompressible_pages=%lu\n",
		   sum.compress_calls, sum.decompress_calls,
		   sum.incompressible_pages);

	zmako_stats_sum(&zmako_h_pcpu_stats, &sum);
	seq_printf(s, "zmako_h compress_calls=%lu decompress_calls=%lu incompressible_pages=%lu\n",
		   sum.compress_calls, sum.decompress_calls,
		   sum.incompressible_pages);
	return 0;
}

DEFINE_SHOW_ATTRIBUTE(zmako_backend_stats);

void zmako_stats_debugfs_create(struct dentry *parent)
{
	if (!parent)
		return;
	debugfs_create_file("zmako_backend_stats", 0444, parent, NULL,
			    &zmako_backend_stats_fops);
}

#endif /* CONFIG_ZRAM_MEMORY_TRACKING */
