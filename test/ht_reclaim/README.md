# ht_reclaim: dta vs ebr vs ebr+ on a many-core machine

Compares the memory reclamation of the lock-free hash table (`make ht=dta|ebr|ebr+`,
see `docs/ebr.md`) with the KUnit benchmarks of the table
(`src/utils/lock-free/ht_tests/suites/kunit_lsv_ht_perf.c`). Every case sweeps
1, 2, 4, ... `num_online_cpus()` participants, so the contention grows with the machine.
The driver itself is not involved: the table is not reachable from the I/O path yet.

| case | what a participant does | contention |
|---|---|---|
| `hit` | pins a prefilled key and puts it back | reads spread over 64K keys |
| `miss` | looks up an absent key | reads, nothing found |
| `hot` | `hit` on the 16 keys of one bucket | reads, everybody on one cache line |
| `churn` | inserts a new key and removes it | writes: every op retires a cell |
| `stall-pool` | one participant stalls inside a traversal, the rest churn, pool of 69K cells | garbage held back, inserts fail |
| `memory` | nothing, reports bytes per entry | |

## Machine requirements

- Linux with root, kernel headers of the running kernel (`/lib/modules/$(uname -r)/build`),
  gcc, make, and KUnit in the kernel: as a module (`CONFIG_KUNIT=m`; Fedora:
  `kernel-modules-internal`) or built in (`CONFIG_KUNIT=y`). Without it the module has
  no benchmarks at all (`grep CONFIG_KUNIT= /boot/config-$(uname -r)`).
  Developed on Fedora 7.2.9 aarch64; the driver is documented as compatible with 7.2.9.
- `lscpu`, `numactl` (optional, goes to the metadata).
- Python 3 with pandas, numpy, matplotlib for `analyze.py`, on this machine or any other.
- A quiet machine. Pin the frequency governor to `performance` and stop other load.
  A one-socket and a two-socket run answer different questions (cores vs NUMA), so
  it is worth doing both and comparing them with `analyze.py`.

## Clone and run

```bash
git clone https://github.com/qrutyy/ls-bdd
cd ls-bdd
git switch bench/ht-reclaim

# 1. look at the plan, nothing is touched
sudo test/ht_reclaim/run.sh --dry-run

# 2. quick sanity run: 2 repeats, a few minutes
sudo test/ht_reclaim/run.sh --repeats 2 --out /tmp/htr-smoke

# 3. the real run: 10 repeats of everything (see "How long" below)
sudo test/ht_reclaim/run.sh --repeats 10 --out ~/htr-$(hostname -s)

# 4. tables and plots (anywhere, the result directory is self-contained)
python3 -m venv .venv && . .venv/bin/activate && pip install pandas numpy matplotlib
python3 test/ht_reclaim/analyze.py ~/htr-$(hostname -s)
# the report is in ~/htr-<host>/report/
```

Several machines in one plot: `analyze.py DIR_A DIR_B --out report_both`.

### Options of `run.sh`

| option | |
|---|---|
| `--repeats N` | runs of each (variant, case), default 10. The order of the variants rotates every round |
| `--run-ms MS` | length of one step of a scaling case, default 10000. Passed to the module as `htb_run_ms` |
| `--variants "dta ebr ebr+"` | a subset |
| `--cases "hit miss hot churn stall-pool memory"` | a subset |
| `--cpus N` | keeps CPUs `0..N-1` online for the run (hotplug) and restores them on exit. Use it to take one socket or to sweep the machine size |
| `--out DIR` | where to write |
| `--unbounded-stall` + `--cases "... stall"` | adds the case with unbounded garbage, see the warning below |

Every run builds the three modules into `OUT/build_<variant>` (a copy, the sources
stay clean). One `insmod` per (variant, round) runs all the chosen cases, picked by the
module parameter `htb_cases` (with `htb_run_ms` for the step length), the KUnit filter is
not needed for that. With KUnit as a module `run.sh` also sets its filter, so the
regression and stress suites of `lsv.ko` do not run; with built-in KUnit the filter cannot
be set, those suites run on every `insmod` and add about a minute each
(`--no-kunit-filter` makes the module case behave the same way, for testing).

### How long

One round is 3 variants x 5 cases, the cases of a variant share one module load. A scaling case
takes `--run-ms` per step (default 10 s) and has `log2(CPUs)+1` steps; `stall-pool`
takes 6 s. On 128 CPUs that is 8 steps, so about 80 s per scaling case, 4 of them per
variant: roughly 16-17 min per round and `--repeats 10` in about 2.5-3 hours (an
estimate from the arithmetic, not a measurement), plus the builds. With
`--run-ms 1000` it is about 10 times shorter but each point is one noisy second;
`--repeats 5 --run-ms 5000` is a reasonable middle. KUnit has a base timeout of 300 s per case (slow cases may get more, the check is conservative),
so `run.sh` refuses a `--run-ms` that would not fit.

### Memory warning: the `stall` case

`stall` (unbounded garbage while one participant is stalled for 6 s) is excluded by
default. On 4 CPUs it reached 20M retired cells (about 0.7 GB); on 128 CPUs it
grows with the number of churning participants (rough extrapolation: tens of GB) and
can OOM the machine. Enable it only with enough RAM, and start with `--cpus 16`.

## What is written

```
OUT/meta.txt                   kernel, lscpu, numactl -H, governors, git commit, ...
OUT/build_<variant>/           the built modules and build logs
OUT/raw/<variant>/all_r<N>.txt      KUnit output of each (variant, round)
OUT/report/runs.csv            one row per (variant, case, threads, repeat)
OUT/report/summary.csv         median and bootstrap 95% CI over the repeats
OUT/report/compare.csv         ebr+ against ebr: ratio, CI, permutation p-value
OUT/report/memory.csv          bytes per entry
OUT/report/<metric>_<case>.png metric vs participants (kops_s, p50, p99, p99.9)
OUT/report/ratio_kops_s.png    ebr+ / ebr per case; ringed points have p < 0.01
OUT/report/ratio_p99.png
OUT/report/stall.png           peak cells (stall) and failed inserts (stall-pool)
```

With fewer than 5 repeats `analyze.py` warns: the intervals and p-values mean little.
Treat p-values of the 20+ comparisons in `compare.csv` with care, they are not
corrected for multiple testing.

## Reading the results

- The throughput of `stall-pool` counts failed inserts as operations, and a failed
  operation is cheap, so a variant that fails more looks faster. Read it together
  with `failed` in `stall.png`.
- `ns/op` in the raw output is CPU time of one participant per operation, `kops/s`
  is the sum of all participants.
- Results of different kernels, CPUs or governors are not comparable with each other.
