#!/bin/bash
# A trial of the whole paper run, in minutes instead of days: both builds, all
# three experiments, every point once, 1 s of a run and 1 s of a warm-up, the
# figures at the end. Run from test/ as root:
#
#   sudo ./smoke_paper.sh            # build, measure, plot
#   sudo ./smoke_paper.sh --dry-run  # print what would be run
#
# It checks that the builds load, that fio runs on the drive, that every point
# of the matrices is measured and that the figures are drawn. The numbers are
# of no use: the runs are 1 s long. The region is cut to 0.2% of the drive (10% in
# the paper experiments), so the preconditioning of a point takes seconds. The drive is overwritten, as in the paper run.
#
# Results and figures: $SMOKE_DIR (a new directory in /tmp by default).

set -euo pipefail
cd "$(dirname "$0")"

SMOKE_DIR=${SMOKE_DIR:-$(mktemp -d /tmp/lsv-smoke.XXXXXX)}
mkdir -p "$SMOKE_DIR/experiments"

for exp in paper_scaling paper_ops paper_lat; do
	sed -e 's/^runtime = .*/runtime = 1/' \
		-e 's/^ramp_time = .*/ramp_time = 1/' \
		-e 's/^repeats = .*/repeats = 1/' \
		-e 's/^region = .*/region = 0.002/' \
		"experiments/$exp.toml" >"$SMOKE_DIR/experiments/$exp.toml"
done
# paper_lat has no warm-up: keep it so
sed -i.bak '/^ramp_time/d' "$SMOKE_DIR/experiments/paper_lat.toml"
rm -f "$SMOKE_DIR/experiments/paper_lat.toml.bak"

echo "smoke run in $SMOKE_DIR"
EXP_DIR="$SMOKE_DIR/experiments" OUT="$SMOKE_DIR/results" FIG="$SMOKE_DIR/figures" \
	ROUNDS=1 ./run_paper.sh "$@"
echo "figures: $SMOKE_DIR/figures"
