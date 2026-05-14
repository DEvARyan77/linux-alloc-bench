# linux-alloc-bench

A Linux kernel module that benchmarks **kmalloc**, **kzalloc**, **vmalloc**, and **slab (kmem_cache)** allocators across a configurable range of allocation sizes, exposing results via debugfs for Python analysis.

---

## What it measures

For each `(allocator, size)` pair, runs `iterations` alloc+free cycles measuring latency via `ktime_get_ns()`:

| Metric | Description |
|--------|-------------|
| `alloc_avg_ns` | Mean allocation latency |
| `alloc_min_ns` | Best-case allocation |
| `alloc_max_ns` | Worst-case (cache miss / page fault) |
| `free_avg_ns`  | Mean free latency |
| `failures`     | Allocation failures (OOM conditions) |

---

## Directory layout

```
linux-alloc-bench/
├── src/alloc_bench.c        # kernel module
├── test/alloc_analysis.py   # Python: parse debugfs CSV → charts + heatmap
├── Makefile
└── README.md
```

---

## Build & load

```bash
sudo apt install linux-headers-$(uname -r) build-essential

git clone https://github.com/<you>/linux-alloc-bench.git
cd linux-alloc-bench
make

# Load (runs benchmark immediately)
sudo insmod alloc_bench.ko
dmesg | grep alloc_bench

# Custom parameters
sudo insmod alloc_bench.ko iterations=2000 min_order=4 max_order=20
```

---

## Reading results

```bash
# Mount debugfs if needed
sudo mount -t debugfs none /sys/kernel/debug

# Human-readable summary table
cat /sys/kernel/debug/alloc_bench/summary

# Raw CSV
cat /sys/kernel/debug/alloc_bench/results

# Re-run without reloading the module
echo 1 | sudo tee /sys/kernel/debug/alloc_bench/run
```

### Example summary output

```
═══ kmalloc ═══
size            alloc_avg  alloc_min  alloc_max  │   free_avg   free_min   free_max  fail
────────────  ──────────  ──────────  ──────────  ┼  ──────────  ──────────  ──────────  ────
8                     84          62         412  │          71          54         388     0
16                    86          63         401  │          72          55         371     0
32                    89          65         445  │          74          56         402     0
...
4096                 312         201        2841  │         128          89        1204     0

═══ vmalloc ═══
4096                1842        1201       18432  │         892         701        9841     0
```

---

## Python analysis

```bash
pip install matplotlib numpy

# Live from debugfs
sudo python3 test/alloc_analysis.py

# From saved file
python3 test/alloc_analysis.py --file results.csv

# Table only (no GUI)
sudo python3 test/alloc_analysis.py --no-plot
```

Produces three charts saved to the current directory:
- `latency_vs_size.png` — alloc & free latency curves per allocator
- `latency_heatmap.png` — 2D heatmap (allocator × size)
- `comparison_4k.png`   — bar chart at 4 KB

---

## Key findings (typical x86_64 / Arm64)

- **kmalloc** < 200 ns average for sizes up to 256 bytes (hot slab cache path)
- **vmalloc** 5–10× slower than kmalloc for small sizes (TLB mapping overhead)
- **slab cache** competitive with kmalloc; advantage grows with high-frequency same-size allocation (e.g. network packet descriptors)
- Allocation latency spikes at slab size boundaries — visible as steps in the latency curve

These findings directly inform driver buffer sizing decisions (e.g. choosing between `kmalloc` DMA coherent buffers vs `vmalloc` scatter-gather in SoC drivers).

---

## Kernel APIs used

- `ktime_get_ns()` — high-resolution monotonic timer
- `kmalloc` / `kzalloc` / `kfree` — slab-backed general allocator
- `vmalloc` / `vfree` — virtually-contiguous allocator
- `kmem_cache_create` / `kmem_cache_alloc` / `kmem_cache_free` — custom slab cache
- `debugfs_create_dir` / `DEFINE_SHOW_ATTRIBUTE` — debugfs interface
- `div_u64` — 64-bit division (no libgcc dependency)
- `cond_resched()` — cooperative scheduling to avoid soft-lockup

---

## Unload

```bash
sudo rmmod alloc_bench
```

---

## License

GPL-2.0-only
