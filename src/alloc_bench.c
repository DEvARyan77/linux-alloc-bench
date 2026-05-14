/*
 * alloc_bench.c — Linux kernel memory allocator benchmark module
 *
 * Stress-tests kmalloc, kzalloc, vmalloc, and kmem_cache (slab) allocators
 * across a configurable range of sizes and iteration counts.
 * Measures allocation + free latency using ktime_get_ns().
 *
 * Results are exposed via debugfs:
 *   /sys/kernel/debug/alloc_bench/results    — CSV: allocator,size,lat_ns
 *   /sys/kernel/debug/alloc_bench/summary    — human-readable stats table
 *   /sys/kernel/debug/alloc_bench/run        — write "1" to trigger a run
 *
 * Module parameters:
 *   iterations=N     — allocations per (allocator, size) pair (default 1000)
 *   min_order=N      — min allocation size = 2^N bytes  (default 3  → 8 B)
 *   max_order=N      — max allocation size = 2^N bytes  (default 17 → 128 KB)
 *   run_on_load=1    — run benchmark at insmod time (default 1)
 *
 * Author: Dev Aryan <devaryan7766@gmail.com>
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/debugfs.h>
#include <linux/ktime.h>
#include <linux/seq_file.h>
#include <linux/mutex.h>
#include <linux/sort.h>
#include <linux/random.h>

static unsigned int iterations   = 1000;
static unsigned int min_order    = 3;    /* 8 B   */
static unsigned int max_order    = 17;   /* 128 KB */
static bool         run_on_load  = true;

module_param(iterations,  uint, 0444);
module_param(min_order,   uint, 0444);
module_param(max_order,   uint, 0444);
module_param(run_on_load, bool, 0444);
MODULE_PARM_DESC(iterations,  "Allocations per (allocator, size) pair");
MODULE_PARM_DESC(min_order,   "Min alloc size as power-of-2 exponent (bytes)");
MODULE_PARM_DESC(max_order,   "Max alloc size as power-of-2 exponent (bytes)");
MODULE_PARM_DESC(run_on_load, "Run benchmark at module load time");

enum alloc_type {
	ALLOC_KMALLOC = 0,
	ALLOC_KZALLOC,
	ALLOC_VMALLOC,
	ALLOC_SLAB,
	ALLOC_TYPE_COUNT
};

static const char * const alloc_names[] = {
	[ALLOC_KMALLOC] = "kmalloc",
	[ALLOC_KZALLOC] = "kzalloc",
	[ALLOC_VMALLOC] = "vmalloc",
	[ALLOC_SLAB]    = "slab_cache",
};

struct bench_result {
	enum alloc_type  type;
	size_t           size;
	u64              alloc_min_ns;
	u64              alloc_max_ns;
	u64              alloc_avg_ns;
	u64              free_min_ns;
	u64              free_max_ns;
	u64              free_avg_ns;
	unsigned int     failures;
};

#define MAX_RESULTS  (ALLOC_TYPE_COUNT * 32) 

static struct bench_result results[MAX_RESULTS];
static unsigned int        n_results;
static struct kmem_cache  *bench_cache; 
static struct dentry      *dbg_dir;
static DEFINE_MUTEX(bench_mutex);

static void bench_one(enum alloc_type type, size_t size,
		      struct bench_result *out)
{
	u64 t0, t1;
	u64 alloc_total = 0, free_total = 0;
	u64 alloc_min = U64_MAX, alloc_max = 0;
	u64 free_min  = U64_MAX, free_max  = 0;
	unsigned int failures = 0;
	unsigned int i;

	if (type == ALLOC_SLAB) {
		if (bench_cache)
			kmem_cache_destroy(bench_cache);
		bench_cache = kmem_cache_create("alloc_bench_cache", size,
						0, SLAB_HWCACHE_ALIGN, NULL);
		if (!bench_cache) {
			out->failures = iterations;
			return;
		}
	}

	for (i = 0; i < iterations; i++) {
		void *ptr = NULL;

		t0 = ktime_get_ns();

		switch (type) {
		case ALLOC_KMALLOC:  ptr = kmalloc(size, GFP_KERNEL); break;
		case ALLOC_KZALLOC:  ptr = kzalloc(size, GFP_KERNEL); break;
		case ALLOC_VMALLOC:  ptr = vmalloc(size);             break;
		case ALLOC_SLAB:     ptr = kmem_cache_alloc(bench_cache, GFP_KERNEL); break;
		default: break;
		}

		t1 = ktime_get_ns();

		if (!ptr) { failures++; continue; }

		*(volatile u8 *)ptr = 0xAB;
		if (size > 1)
			*((volatile u8 *)ptr + size - 1) = 0xCD;

		u64 alloc_ns = t1 - t0;
		alloc_total += alloc_ns;
		if (alloc_ns < alloc_min) alloc_min = alloc_ns;
		if (alloc_ns > alloc_max) alloc_max = alloc_ns;

		t0 = ktime_get_ns();

		switch (type) {
		case ALLOC_KMALLOC:
		case ALLOC_KZALLOC:  kfree(ptr);                           break;
		case ALLOC_VMALLOC:  vfree(ptr);                           break;
		case ALLOC_SLAB:     kmem_cache_free(bench_cache, ptr);    break;
		default: break;
		}

		t1 = ktime_get_ns();

		u64 free_ns = t1 - t0;
		free_total += free_ns;
		if (free_ns < free_min) free_min = free_ns;
		if (free_ns > free_max) free_max = free_ns;

		if ((i & 0xFF) == 0)
			cond_resched();
	}

	unsigned int success = iterations - failures;
	out->type          = type;
	out->size          = size;
	out->failures      = failures;
	out->alloc_min_ns  = (success > 0) ? alloc_min : 0;
	out->alloc_max_ns  = alloc_max;
	out->alloc_avg_ns  = (success > 0) ? div_u64(alloc_total, success) : 0;
	out->free_min_ns   = (success > 0) ? free_min  : 0;
	out->free_max_ns   = free_max;
	out->free_avg_ns   = (success > 0) ? div_u64(free_total, success) : 0;
}

static void run_benchmark(void)
{
	unsigned int order, t;
	unsigned int idx = 0;

	pr_info("alloc_bench: starting benchmark (iter=%u, orders %u..%u)\n",
		iterations, min_order, max_order);

	for (t = 0; t < ALLOC_TYPE_COUNT; t++) {
		for (order = min_order; order <= max_order && idx < MAX_RESULTS; order++) {
			size_t size = (size_t)1 << order;

			if (t == ALLOC_VMALLOC && size < PAGE_SIZE)
				size = PAGE_SIZE;

			if ((t == ALLOC_KMALLOC || t == ALLOC_KZALLOC) &&
			    size > (1UL << 22))
				continue;

			bench_one(t, size, &results[idx]);
			pr_debug("alloc_bench: %s size=%-8zu alloc_avg=%-6llu ns free_avg=%-6llu ns\n",
				 alloc_names[t], size,
				 results[idx].alloc_avg_ns,
				 results[idx].free_avg_ns);
			idx++;
		}
	}

	n_results = idx;

	if (bench_cache) {
		kmem_cache_destroy(bench_cache);
		bench_cache = NULL;
	}

	pr_info("alloc_bench: done — %u results\n", n_results);
}

static int results_csv_show(struct seq_file *s, void *unused)
{
	unsigned int i;

	seq_puts(s, "allocator,size_bytes,"
		    "alloc_avg_ns,alloc_min_ns,alloc_max_ns,"
		    "free_avg_ns,free_min_ns,free_max_ns,failures\n");

	mutex_lock(&bench_mutex);
	for (i = 0; i < n_results; i++) {
		struct bench_result *r = &results[i];
		seq_printf(s, "%s,%zu,%llu,%llu,%llu,%llu,%llu,%llu,%u\n",
			   alloc_names[r->type], r->size,
			   r->alloc_avg_ns, r->alloc_min_ns, r->alloc_max_ns,
			   r->free_avg_ns,  r->free_min_ns,  r->free_max_ns,
			   r->failures);
	}
	mutex_unlock(&bench_mutex);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(results_csv);

static int summary_show(struct seq_file *s, void *unused)
{
	unsigned int i;
	enum alloc_type prev_type = ALLOC_TYPE_COUNT;

	mutex_lock(&bench_mutex);

	if (n_results == 0) {
		seq_puts(s, "No results yet. Write '1' to /sys/kernel/debug/alloc_bench/run\n");
		goto out;
	}

	for (i = 0; i < n_results; i++) {
		struct bench_result *r = &results[i];

		if (r->type != prev_type) {
			seq_printf(s, "\n═══ %s ═══\n", alloc_names[r->type]);
			seq_printf(s, "%-12s  %8s  %8s  %8s  │  %8s  %8s  %8s  %s\n",
				   "size", "alloc_avg", "alloc_min", "alloc_max",
				   "free_avg",  "free_min",  "free_max", "fail");
			seq_puts(s,    "────────────  ────────  ────────  ────────  "
				       "┼  ────────  ────────  ────────  ────\n");
			prev_type = r->type;
		}

		seq_printf(s, "%-12zu  %8llu  %8llu  %8llu  │  %8llu  %8llu  %8llu  %u\n",
			   r->size,
			   r->alloc_avg_ns, r->alloc_min_ns, r->alloc_max_ns,
			   r->free_avg_ns,  r->free_min_ns,  r->free_max_ns,
			   r->failures);
	}
	seq_puts(s, "\n(all latencies in nanoseconds)\n");

out:
	mutex_unlock(&bench_mutex);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(summary);

static ssize_t run_write(struct file *f, const char __user *buf,
			 size_t count, loff_t *ppos)
{
	char c;

	if (count < 1 || get_user(c, buf))
		return -EFAULT;

	if (c == '1') {
		mutex_lock(&bench_mutex);
		n_results = 0;
		run_benchmark();
		mutex_unlock(&bench_mutex);
	}
	return count;
}

static int run_open(struct inode *i, struct file *f) { return 0; }
static const struct file_operations run_fops = {
	.owner = THIS_MODULE,
	.open  = run_open,
	.write = run_write,
};

static int __init alloc_bench_init(void)
{
	dbg_dir = debugfs_create_dir("alloc_bench", NULL);
	if (IS_ERR(dbg_dir))
		return PTR_ERR(dbg_dir);

	debugfs_create_file("results", 0444, dbg_dir, NULL, &results_csv_fops);
	debugfs_create_file("summary", 0444, dbg_dir, NULL, &summary_fops);
	debugfs_create_file("run",     0200, dbg_dir, NULL, &run_fops);

	pr_info("alloc_bench: loaded (iter=%u, orders %u..%u)\n",
		iterations, min_order, max_order);

	if (run_on_load) {
		mutex_lock(&bench_mutex);
		run_benchmark();
		mutex_unlock(&bench_mutex);
	}

	return 0;
}

static void __exit alloc_bench_exit(void)
{
	if (bench_cache)
		kmem_cache_destroy(bench_cache);
	debugfs_remove_recursive(dbg_dir);
	pr_info("alloc_bench: unloaded\n");
}

module_init(alloc_bench_init);
module_exit(alloc_bench_exit);

MODULE_AUTHOR("Dev Aryan <devaryan7766@gmail.com>");
MODULE_DESCRIPTION("Kernel memory allocator benchmark — kmalloc/vmalloc/slab via debugfs");
MODULE_LICENSE("GPL v2");
