#!/bin/bash
# The experiments of the paper figures for both builds of the module, and the
# figures. Run from test/ as root:
#
#   sudo ./run_paper.sh            # build, measure, plot
#   sudo ./run_paper.sh --dry-run  # print what would be run
#
# Builds: lf (lock-free) and bl (blocking, a spinlock per bucket).
# Experiments: paper_scaling (the choice of 8 sources and queue depth 32), paper_ops (fig. 3),
# paper_lat (not in the final text of the paper). null_blk and the number of buckets (figs. 4-6)
# are separate: paper_ops_nullblk.toml and paper_buckets_nullblk.toml, see their headers.
#
# The measurement goes in rounds: a round is one repeat of every point of the three
# experiments, the builds taking turns within it, so a drift of the machine (a warm
# drive, the temperature) is shared by both builds. ROUNDS rounds make the repeats.
#
# A run that fails (fio error, say) does not stop the script: the failures are listed
# in failures.jsonl of the result directory, counted, and the script exits with 1 after
# the figures, if there were any.
#
# Results: $OUT/<build>/<experiment>/<experiment>-<time>/, a directory per round.
# An interrupted round goes on with
#   python3 -m lsvtest run --resume <that directory> --ko build/lsbdd-<build>.ko
# the following ones with FROM=<round> ./run_paper.sh, and the figures are made again
# with the last command of this script.
#
# Environment: OUT (results/paper), FIG (figures), KO_DIR (build), KDIR (the kernel
# build tree), PYTHON (python3), ROUNDS (20, the repeats of the experiments), FROM (1),
# EXP_DIR (experiments, where paper_*.toml are).

set -euo pipefail
cd "$(dirname "$0")"

DRY=""
[ "${1:-}" = "--dry-run" ] && DRY="--dry-run"

OUT=${OUT:-results/paper}
FIG=${FIG:-figures}
KO_DIR=${KO_DIR:-build}
KDIR=${KDIR:-/lib/modules/$(uname -r)/build}
PY=${PYTHON:-python3}
ROUNDS=${ROUNDS:-20}
FROM=${FROM:-1}
BAD=0
EXP_DIR=${EXP_DIR:-experiments}
SRC=$(cd ../src && pwd)

build() { # build name, make arguments
	local name=$1
	shift
	make -C "$KDIR" M="$SRC" "$@" clean >/dev/null
	make -C "$SRC" "$@" modules
	cp "$SRC/lsbdd.ko" "$KO_DIR/lsbdd-$name.ko"
}

run() { # build name, experiment, lsvtest arguments
	local name=$1 exp=$2
	shift 2
	$PY -m lsvtest run "$EXP_DIR/$exp.toml" --ko "$KO_DIR/lsbdd-$name.ko" \
		--out "$OUT/$name/$exp" --repeats 1 $DRY "$@" || {
		echo "!!! $name $exp: some runs failed (round $round)"
		BAD=$((BAD + 1))
	}
}

if [ -z "$DRY" ]; then
	mkdir -p "$KO_DIR"
	build lf type=lf
	build bl type=sy
fi

for round in $(seq "$FROM" "$ROUNDS"); do
	echo "=== round $round of $ROUNDS"
	for exp in paper_scaling paper_ops paper_lat; do
		run lf "$exp" --tag mode=lf
		run bl "$exp" --tag mode=sy
	done
done

if [ -z "$DRY" ]; then
	$PY -m lsvtest figures "$OUT"/*/*/* --out "$FIG"
fi

if [ "$BAD" -ne 0 ]; then
	echo "$BAD experiment runs had failures: see failures.jsonl in $OUT/*/*/*"
	exit 1
fi
