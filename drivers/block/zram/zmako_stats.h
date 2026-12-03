/* SPDX-License-Identifier: GPL-2.0 */
/*
 * zmako_stats.h — P14/O6: per-cpu call counters for zmako/zmako_h backends.
 * Exposed via debugfs under /sys/kernel/debug/zram/zmako_backend_stats.
 * Gated by CONFIG_ZRAM_MEMORY_TRACKING (which implies DEBUG_FS).
 */
#ifndef _ZRAM_ZMAKO_STATS_H
#define _ZRAM_ZMAKO_STATS_H

#include <linux/percpu.h>
#include <linux/types.h>

/* debugfs 接口的参数类型：仅需前向声明，避免为单个指针引入 dcache.h 依赖。
 * 缺少该声明时，参数列表内的 struct dentry 只有函数原型作用域，
 * clang 会报 -Wvisibility（仅声明在该函数内可见）。 */
struct dentry;

struct zmako_backend_stats {
	unsigned long compress_calls;
	unsigned long decompress_calls;
	unsigned long incompressible_pages;
};

#ifdef CONFIG_ZRAM_MEMORY_TRACKING

DECLARE_PER_CPU(struct zmako_backend_stats, zmako_pcpu_stats);
DECLARE_PER_CPU(struct zmako_backend_stats, zmako_h_pcpu_stats);

static inline void zmako_stats_compress(unsigned long dst_len)
{
	struct zmako_backend_stats *st = this_cpu_ptr(&zmako_pcpu_stats);

	st->compress_calls++;
	if (dst_len >= PAGE_SIZE)
		st->incompressible_pages++;
}

static inline void zmako_stats_decompress(void)
{
	this_cpu_inc(zmako_pcpu_stats.decompress_calls);
}

static inline void zmako_h_stats_compress(unsigned long dst_len)
{
	struct zmako_backend_stats *st = this_cpu_ptr(&zmako_h_pcpu_stats);

	st->compress_calls++;
	if (dst_len >= PAGE_SIZE)
		st->incompressible_pages++;
}

static inline void zmako_h_stats_decompress(void)
{
	this_cpu_inc(zmako_h_pcpu_stats.decompress_calls);
}

void zmako_stats_debugfs_create(struct dentry *parent);

#else /* !CONFIG_ZRAM_MEMORY_TRACKING */

static inline void zmako_stats_compress(unsigned long dst_len) {}
static inline void zmako_stats_decompress(void) {}
static inline void zmako_h_stats_compress(unsigned long dst_len) {}
static inline void zmako_h_stats_decompress(void) {}
static inline void zmako_stats_debugfs_create(struct dentry *parent) {}

#endif /* CONFIG_ZRAM_MEMORY_TRACKING */

#endif /* _ZRAM_ZMAKO_STATS_H */
