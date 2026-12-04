#!/bin/bash
# Compares the memory reclamation of the lock-free hash table: dta, ebr, ebr+.
#
# Runs the KUnit benchmarks of the table (ht_tests/suites/kunit_lsv_ht_perf.c)
# on a many-core machine. Every case sweeps 1, 2, 4, ... num_online_cpus()
# participants, so the contention grows with the machine:
#
#   hit    pin and put back a prefilled key         reads, keys spread over the table
#   miss   look up a key that is not there          reads that find nothing
#   hot    hit on the 16 keys of a single bucket    reads, one cache line for everybody
#   churn  insert, put, remove a new key            writes: every op retires a cell
#   memory bytes per entry of the table, the cells of the fixture
#   stall-pool  one participant stalls in a traversal, the rest churn, bounded pool
#
# Needs root, kernel headers of the running kernel and the KUnit module
# (CONFIG_KUNIT=m, Fedora: kernel-modules-internal). Results go to --out,
# `analyze.py` turns them into tables and plots.

set -u -o pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)

REPEATS=10
RUN_MS=10000            # length of one step of a scaling case
VARIANTS="dta ebr ebr+"
CASES="hit miss hot churn stall-pool memory"
OUT="$REPO/test/ht_reclaim/results/$(hostname -s)-$(date +%Y%m%d-%H%M%S)"
CPUS=""                 # limit the online CPUs to the first N for the run
UNBOUNDED_STALL=0
FORCE_NO_FILTER=0
DRY=0

usage() {
	cat <<EOF
usage: sudo $0 [options]
  --repeats N        runs of every (variant, case)         [$REPEATS]
  --run-ms MS        length of one step of a scaling case  [$RUN_MS]
  --variants "..."   subset of: dta ebr ebr+               [$VARIANTS]
  --cases "..."      subset of: hit miss hot churn stall-pool memory stall   [$CASES]
  --cpus N           keep only CPUs 0..N-1 online (hotplug, restored on exit)
  --out DIR          results directory                     [$OUT]
  --unbounded-stall  also allow the "stall" case, see below
  --dry-run          print the plan and exit
  --no-kunit-filter  do not use the KUnit filter, run the other suites of the module too

The "stall" case lets the garbage of a stalled participant grow without a
bound for 6 s: about 20M cells (~0.7 GB) on 4 CPUs and proportionally more on
a bigger machine, so it can OOM it. It is off by default and has to be asked
for both in --cases and with --unbounded-stall.
EOF
}

while [ $# -gt 0 ]; do
	case "$1" in
	--repeats) REPEATS=$2; shift 2 ;;
	--run-ms) RUN_MS=$2; shift 2 ;;
	--variants) VARIANTS=$2; shift 2 ;;
	--cases) CASES=$2; shift 2 ;;
	--cpus) CPUS=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	--unbounded-stall) UNBOUNDED_STALL=1; shift ;;
	--dry-run) DRY=1; shift ;;
	--no-kunit-filter) FORCE_NO_FILTER=1; shift ;;
	-h | --help) usage; exit 0 ;;
	*) echo "unknown option $1" >&2; usage >&2; exit 2 ;;
	esac
done

die() { echo "error: $*" >&2; exit 1; }

# KUnit case name -> --cases word
case_test() {
	case "$1" in
	hit) echo htb_hit ;;
	miss) echo htb_miss ;;
	hot) echo htb_hot_bucket ;;
	churn) echo htb_churn ;;
	stall-pool) echo htb_stalled_full_pool ;;
	memory) echo htb_memory ;;
	stall) echo htb_stalled_unbounded ;;
	*) die "unknown case '$1'" ;;
	esac
}

for v in $VARIANTS; do
	case "$v" in dta | ebr | ebr+) ;; *) die "unknown variant '$v'" ;; esac
done
for c in $CASES; do case_test "$c" >/dev/null; done
case " $CASES " in
*" stall "*) [ "$UNBOUNDED_STALL" = 1 ] || die "case 'stall' needs --unbounded-stall" ;;
esac

echo "variants: $VARIANTS"
echo "cases:    $CASES"
echo "repeats:  $REPEATS"
echo "run-ms:   $RUN_MS (per step, 100..120000)"
echo "out:      $OUT"
[ -n "$CPUS" ] && echo "cpus:     0..$((CPUS - 1)) online"
[ "$DRY" = 1 ] && exit 0

[ "$(id -u)" = 0 ] || die "run as root (insmod, debugfs)"
KDIR=/lib/modules/$(uname -r)/build
[ -d "$KDIR" ] || die "no kernel headers at $KDIR"
# KUnit is either a module (Fedora: kernel-modules-internal) or built in.
if modinfo kunit >/dev/null 2>&1; then
	KUNIT=module
elif [ -d /sys/module/kunit ]; then
	KUNIT=builtin
else
	die "this kernel has no KUnit (CONFIG_KUNIT), check: grep CONFIG_KUNIT= /boot/config-$(uname -r)"
fi
if [ "$FORCE_NO_FILTER" = 1 ]; then
	# as with built-in KUnit: no filter, a kunit module without a leftover one
	rmmod lsv kunit 2>/dev/null
	modprobe kunit enable=1 2>/dev/null
	KUNIT=builtin
fi
mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug ||
	die "debugfs is not mounted"
echo "kunit:    $KUNIT"

mkdir -p "$OUT/raw" || die "cannot create $OUT"

# ---- CPU hotplug (opt-in) -------------------------------------------------
OFFLINED=""
restore_cpus() {
	for c in $OFFLINED; do echo 1 >"/sys/devices/system/cpu/cpu$c/online" 2>/dev/null; done
}
cleanup() {
	rmmod lsv 2>/dev/null
	restore_cpus
}
trap cleanup EXIT INT TERM

if [ -n "$CPUS" ]; then
	total=$(nproc --all)
	if [ "$CPUS" -lt 2 ] || [ "$CPUS" -gt "$total" ]; then
		die "--cpus must be 2..$total"
	fi
	for ((c = CPUS; c < total; c++)); do
		f=/sys/devices/system/cpu/cpu$c/online
		[ -w "$f" ] || continue
		if [ "$(cat "$f")" = 1 ]; then
			echo 0 >"$f" && OFFLINED="$OFFLINED $c"
		fi
	done
fi

# ---- machine description ----------------------------------------------------
{
	echo "date: $(date -Is)"
	echo "host: $(hostname)"
	echo "kernel: $(uname -r)"
	echo "git: $(git -C "$REPO" rev-parse HEAD 2>/dev/null) $(git -C "$REPO" status --porcelain 2>/dev/null | wc -l) dirty files"
	echo "online_cpus: $(nproc)"
	echo "possible_cpus: $(nproc --all)"
	echo "repeats: $REPEATS"
	echo "run_ms: $RUN_MS"
	echo "variants: $VARIANTS"
	echo "cases: $CASES"
	echo "governors: $(sort -u /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor 2>/dev/null | tr '\n' ' ')"
	echo "thp: $(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null)"
	echo "smt: $(cat /sys/devices/system/cpu/smt/active 2>/dev/null)"
	echo "cmdline: $(cat /proc/cmdline)"
	echo; echo "--- lscpu"; lscpu
	echo; echo "--- numactl -H"; numactl -H 2>&1 || cat /sys/devices/system/node/online
	echo; echo "--- free -m"; free -m
} >"$OUT/meta.txt" 2>&1

# ---- builds: out of tree copies, so the sources stay clean -----------------
for v in $VARIANTS; do
	b="$OUT/build_$v"
	if [ ! -f "$b/src/lsv.ko" ]; then
		echo ">> building ht=$v"
		mkdir -p "$b"
		cp -a "$REPO/src" "$b/"
		cp "$REPO/Makefile" "$b/" 2>/dev/null
		find "$b" -name '*.o' -delete
		make -C "$b/src" type=lf ht="$v" modules -j"$(nproc --all)" >"$OUT/build_$v.log" 2>&1 ||
			{ tail -20 "$OUT/build_$v.log"; die "build of ht=$v failed"; }
	fi
done

# KUnit stops a case after its timeout (300 s unless raised), and a scaling case
# does log2(CPUs)+1 steps.
steps=$(($(nproc) > 1 ? $(awk -v n="$(nproc)" 'BEGIN{print int(log(n)/log(2))}') + 1 : 1))
if [ $((steps * RUN_MS / 1000)) -gt 250 ]; then
	die "$steps steps of $RUN_MS ms would hit the KUnit timeout of 300 s, use a smaller --run-ms"
fi

# ---- runs ---------------------------------------------------------------------
# One insmod per (variant, round) runs all the chosen cases: they are picked by
# the module parameter htb_cases. With KUnit as a module its filter additionally
# keeps the other suites of lsv.ko (regression, stress) from running; the filter
# can only be set when the kunit module is loaded, and not at all when it is
# built in, where those suites run on every insmod (about a minute each).
rmmod lsv 2>/dev/null
CASES_CSV=${CASES// /,}

FAILED=0
read -r -a VARR <<<"$VARIANTS"
nvar=${#VARR[@]}

run_one() { # variant round
	local v=$1 r=$2 f c
	f="$OUT/raw/$v/all_r$r.txt"
	rmmod lsv 2>/dev/null
	if [ "$KUNIT" = module ]; then
		rmmod kunit 2>/dev/null
		modprobe kunit enable=1 filter_glob="lsv_ht_${v}_perf" || die "modprobe kunit failed"
	fi
	dmesg -C
	mkdir -p "$OUT/raw/$v"
	if ! insmod "$OUT/build_$v/src/lsv.ko" htb_run_ms="$RUN_MS" htb_cases="$CASES_CSV" 2>"$OUT/insmod.err"; then
		echo "   insmod failed for $v: $(cat "$OUT/insmod.err")"
		FAILED=$((FAILED + 1))
		return 1
	fi
	cat /sys/kernel/debug/kunit/*/results >"$f" 2>/dev/null
	rmmod lsv 2>/dev/null
	for c in $CASES; do
		if ! grep -q "HTB $c " "$f"; then
			echo "   ERROR: no numbers of $v/$c r$r in $f"
			FAILED=$((FAILED + 1))
		fi
	done
	grep -q "not ok.*htb_" "$f" && echo "   WARNING: $v r$r has failed benchmark cases"
	return 0
}

for ((r = 1; r <= REPEATS; r++)); do
	# the order of the variants rotates every round: drift of the machine
	# (thermals, neighbours) does not favour one of them
	for ((k = 0; k < nvar; k++)); do
		v=${VARR[$(((k + r - 1) % nvar))]}
		echo "[round $r/$REPEATS] $v: $CASES_CSV"
		run_one "$v" "$r"
	done
done

[ "$FAILED" -eq 0 ] || echo "WARNING: $FAILED runs produced no numbers"
echo "done: $OUT"
echo "next: python3 $HERE/analyze.py $OUT"
