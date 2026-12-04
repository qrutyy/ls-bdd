#!/usr/bin/env python3
"""Tables and plots of a run.sh result directory.

    python3 analyze.py RESULT_DIR [RESULT_DIR ...] [--out DIR]

With several directories (several machines, or the same one after a change)
the machine name of each is part of the series label and every plot gets all.

Writes to RESULT_DIR/report/:
  runs.csv         one row per (variant, case, threads, repeat)
  summary.csv      median over repeats with a bootstrap 95% CI
  compare.csv      ebr+ against ebr: ratio, CI, permutation p-value
  <metric>_<case>.png   metric against threads, every variant
  ratio_<metric>.png    ebr+ / ebr against threads, every case
  stall.png, memory.csv
"""

import argparse
import re
from pathlib import Path

import matplotlib
import matplotlib.ticker

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd

LINE = re.compile(r"HTB (?P<case>[\w-]+)\s+threads=(?P<threads>\d+) (?P<kv>.*)")
MEM = re.compile(r"HTB memory (?P<kv>.*)")

# case name in the KUnit output -> label
CASES = {
    "hit": "hit: reads over 64K keys",
    "miss": "miss: reads of absent keys",
    "hot": "hot: reads of one bucket (16 keys)",
    "churn": "churn: insert + remove",
    "stall-pool": "stalled participant, bounded pool",
    "stall": "stalled participant, unbounded",
}
METRICS = {
    "kops/s": ("throughput, kops/s (all participants)", "higher is better"),
    "p50": ("median latency of one op, ns", "lower is better"),
    "p99": ("p99 latency of one op, ns", "lower is better"),
    "p99.9": ("p99.9 latency of one op, ns", "lower is better"),
}
# validated categorical palette (slots 1-3), light surface; the contrast of
# orange and aqua is below 3:1, so every series also has its own marker/dash
STYLE = {
    "dta": dict(color="#257de0", marker="o", ls="-"),
    "ebr": dict(color="#f47230", marker="s", ls="--"),
    "ebr+": dict(color="#00b894", marker="^", ls=":"),
}
INK, INK2, GRID = "#191919", "#666666", "#e6e6e6"
RNG = np.random.default_rng(1)


def parse_dir(path: Path, label: str) -> tuple[list[dict], list[dict]]:
    rows, mem = [], []
    for f in sorted((path / "raw").glob("*/*.txt")):
        variant = f.parent.name
        rep = int(re.search(r"_r(\d+)\.txt$", f.name).group(1))
        for line in f.read_text().splitlines():
            m = MEM.search(line)
            if m:
                kv = dict(p.split("=") for p in m["kv"].split() if "=" in p)
                mem.append(
                    {
                        "machine": label,
                        "variant": variant,
                        "repeat": rep,
                        **{k: float(v) for k, v in kv.items()},
                    }
                )
                continue
            m = LINE.search(line)
            if not m or "=" not in m["kv"] or "kops/s" not in m["kv"]:
                continue
            kv = dict(p.split("=") for p in m["kv"].split() if "=" in p)
            rows.append(
                {
                    "machine": label,
                    "variant": variant,
                    "case": m["case"],
                    "threads": int(m["threads"]),
                    "repeat": rep,
                    **{k: float(v) for k, v in kv.items()},
                }
            )
    return rows, mem


def boot_ci(x: np.ndarray, n: int = 2000) -> tuple[float, float]:
    if len(x) < 2:
        return float(x[0]), float(x[0])
    med = np.median(RNG.choice(x, (n, len(x))), axis=1)
    return float(np.percentile(med, 2.5)), float(np.percentile(med, 97.5))


def summarize(df: pd.DataFrame) -> pd.DataFrame:
    out = []
    keys = ["machine", "variant", "case", "threads"]
    for k, g in df.groupby(keys):
        row = dict(zip(keys, k), n=len(g))
        for m in list(METRICS) + ["failed", "cells_peak", "recoveries"]:
            if m not in g:
                continue
            x = g[m].to_numpy()
            lo, hi = boot_ci(x)
            row[m], row[m + "_lo"], row[m + "_hi"] = float(np.median(x)), lo, hi
        out.append(row)
    return pd.DataFrame(out)


def perm_p(a: np.ndarray, b: np.ndarray, n: int = 5000) -> float:
    obs = abs(np.median(b) - np.median(a))
    pool = np.concatenate([a, b])
    hits = 0
    for _ in range(n):
        RNG.shuffle(pool)
        hits += abs(np.median(pool[len(a) :]) - np.median(pool[: len(a)])) >= obs
    return (hits + 1) / (n + 1)


def compare(df: pd.DataFrame, num="ebr+", den="ebr") -> pd.DataFrame:
    out = []
    for (mach, case, thr), g in df.groupby(["machine", "case", "threads"]):
        a, b = g[g.variant == den], g[g.variant == num]
        if a.empty or b.empty:
            continue
        for m in METRICS:
            x, y = a[m].to_numpy(), b[m].to_numpy()
            if len(x) < 2 or len(y) < 2:
                continue
            ratios = np.median(RNG.choice(y, (2000, len(y))), axis=1) / np.median(
                RNG.choice(x, (2000, len(x))), axis=1
            )
            out.append(
                {
                    "machine": mach,
                    "case": case,
                    "threads": thr,
                    "metric": m,
                    f"{den}": np.median(x),
                    f"{num}": np.median(y),
                    "ratio": np.median(y) / np.median(x),
                    "ratio_lo": np.percentile(ratios, 2.5),
                    "ratio_hi": np.percentile(ratios, 97.5),
                    "p": perm_p(x, y),
                    "n_den": len(x),
                    "n_num": len(y),
                }
            )
    return pd.DataFrame(out)


def style_axes(ax, ylabel, title, subtitle=None):
    ax.set_xscale("log", base=2)
    ax.xaxis.set_minor_locator(matplotlib.ticker.NullLocator())
    ax.set_xlabel("participants (workers, one per CPU)", color=INK2)
    ax.set_ylabel(ylabel, color=INK2)
    ax.set_title(title, loc="left", color=INK, fontsize=12, pad=18 if subtitle else 8)
    if subtitle:
        ax.text(0, 1.02, subtitle, transform=ax.transAxes, color=INK2, fontsize=9)
    ax.grid(True, color=GRID, lw=0.8)
    ax.set_axisbelow(True)
    for s in ("top", "right"):
        ax.spines[s].set_visible(False)
    for s in ("left", "bottom"):
        ax.spines[s].set_color(GRID)
    ax.tick_params(colors=INK2)


def series_label(machine, variant, multi):
    return f"{variant} ({machine})" if multi else variant


def plot_metric(summ, case, metric, out: Path):
    d = summ[summ.case == case]
    if d.empty or metric not in d:
        return
    machines = sorted(d.machine.unique())
    multi = len(machines) > 1
    fig, ax = plt.subplots(figsize=(7.2, 4.4), dpi=150)
    for mi, mach in enumerate(machines):
        for variant, st in STYLE.items():
            g = d[(d.machine == mach) & (d.variant == variant)].sort_values("threads")
            if g.empty:
                continue
            kw = dict(st)
            if multi:
                kw["alpha"] = 1.0 if mi == 0 else 0.55
            ax.plot(
                g.threads,
                g[metric],
                lw=2,
                ms=6,
                mec="white",
                mew=1,
                label=series_label(mach, variant, multi),
                **kw,
            )
            ax.fill_between(
                g.threads,
                g[metric + "_lo"],
                g[metric + "_hi"],
                color=st["color"],
                alpha=0.15,
                lw=0,
            )
    label, hint = METRICS[metric]
    style_axes(
        ax,
        label,
        CASES.get(case, case),
        f"{hint}; band = bootstrap 95% CI of the median",
    )
    thr = sorted(d.threads.unique())
    ax.set_xticks(thr)
    ax.set_xticklabels([str(t) for t in thr])
    if metric != "kops/s":
        ax.set_yscale("log")
    ax.legend(frameon=False, labelcolor=INK, fontsize=9)
    fig.tight_layout()
    fig.savefig(out / f"{metric.replace('/', '_')}_{case}.png")
    plt.close(fig)


def plot_ratio(cmp, metric, out: Path):
    d = cmp[(cmp.metric == metric)]
    if d.empty:
        return
    cases = [c for c in CASES if c in set(d.case)]
    cols = 2
    rows = (len(cases) + 1) // cols
    fig, axes = plt.subplots(
        rows, cols, figsize=(10, 3.3 * rows), dpi=150, squeeze=False
    )
    for ax, case in zip(axes.flat, cases):
        for mach in sorted(d.machine.unique()):
            g = d[(d.case == case) & (d.machine == mach)].sort_values("threads")
            ax.errorbar(
                g.threads,
                g.ratio,
                yerr=[g.ratio - g.ratio_lo, g.ratio_hi - g.ratio],
                color="#00b894",
                marker="^",
                lw=2,
                ms=6,
                mec="white",
                capsize=3,
                label=mach,
            )
            sig = g[g.p < 0.01]
            ax.plot(sig.threads, sig.ratio, "o", ms=11, mfc="none", mec=INK, mew=1.2)
        ax.axhline(1, color=INK2, lw=1)
        style_axes(ax, "ebr+ / ebr", CASES[case])
        ax.set_xticks(sorted(d.threads.unique()))
        ax.set_xticklabels([str(t) for t in sorted(d.threads.unique())])
        ax.set_xlabel("participants")
    for ax in axes.flat[len(cases) :]:
        ax.axis("off")
    hint = METRICS[metric][1]
    fig.suptitle(
        f"ebr+ relative to ebr, {METRICS[metric][0]} ({hint}); ringed: p < 0.01",
        x=0.01,
        ha="left",
        color=INK,
        fontsize=12,
    )
    fig.tight_layout(rect=(0, 0, 1, 0.96))
    fig.savefig(out / f"ratio_{metric.replace('/', '_')}.png")
    plt.close(fig)


def plot_stall(summ, out: Path):
    panels = [
        ("stall", "cells_peak", "peak of live + retired cells"),
        ("stall-pool", "failed", "failed inserts, bounded pool"),
    ]
    panels = [
        p
        for p in panels
        if not summ[(summ.case == p[0])].empty and p[1] in summ.columns
    ]
    if not panels:
        return
    fig, axes = plt.subplots(
        1, len(panels), figsize=(5.2 * len(panels), 3.8), dpi=150, squeeze=False
    )
    mil = matplotlib.ticker.FuncFormatter(lambda v, _: f"{v / 1e6:g}M")
    for ax, (case, metric, title) in zip(axes[0], panels):
        g = summ[summ.case == case]
        for mi, mach in enumerate(sorted(g.machine.unique())):
            gm = g[g.machine == mach]
            xs = np.arange(len(STYLE)) + mi * 0.0
            vals = [
                gm[gm.variant == v][metric].mean()
                if not gm[gm.variant == v].empty
                else 0
                for v in STYLE
            ]
            ax.bar(xs, vals, width=0.6, color=[STYLE[v]["color"] for v in STYLE])
            ax.set_xticks(xs)
            ax.set_xticklabels(list(STYLE))
            for x, v in zip(xs, vals):
                ax.text(
                    x,
                    v,
                    f"{v / 1e6:.1f}M",
                    ha="center",
                    va="bottom",
                    color=INK2,
                    fontsize=8,
                )
        ax.yaxis.set_major_formatter(mil)
        ax.set_title(
            f"{title}\n{case}, {int(g.threads.iloc[0])} busy participants",
            loc="left",
            color=INK,
            fontsize=10,
        )
        ax.grid(True, axis="y", color=GRID)
        ax.set_axisbelow(True)
        for sp in ("top", "right"):
            ax.spines[sp].set_visible(False)
        for sp in ("left", "bottom"):
            ax.spines[sp].set_color(GRID)
        ax.tick_params(colors=INK2)
    fig.tight_layout()
    fig.savefig(out / "stall.png")
    plt.close(fig)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("dirs", nargs="+", type=Path)
    ap.add_argument("--out", type=Path)
    args = ap.parse_args()

    rows, mems = [], []
    for d in args.dirs:
        meta = (d / "meta.txt").read_text() if (d / "meta.txt").exists() else ""
        host = re.search(r"^host: (.*)$", meta, re.M)
        cpus = re.search(r"^online_cpus: (\d+)", meta, re.M)
        label = (
            f"{host[1].split('.')[0] if host else d.name}, {cpus[1]} cpu"
            if cpus
            else d.name
        )
        r, m = parse_dir(d, label)
        rows += r
        mems += m
    if not rows:
        raise SystemExit(
            "no results found (looked for RESULT_DIR/raw/<variant>/<case>_r<N>.txt)"
        )

    reps = (
        pd.DataFrame(rows)
        .groupby(["machine", "variant", "case", "threads"])
        .repeat.nunique()
        .min()
    )
    if reps < 5:
        print(
            f"WARNING: only {reps} repeats per point, the CIs and p-values below are close to "
            "meaningless. Use --repeats 10 or more.\n"
        )

    out = args.out or args.dirs[0] / "report"
    out.mkdir(parents=True, exist_ok=True)
    df = pd.DataFrame(rows)
    df.to_csv(out / "runs.csv", index=False)
    summ = summarize(df)
    summ.to_csv(out / "summary.csv", index=False)
    cmp = compare(df)
    cmp.to_csv(out / "compare.csv", index=False)
    if mems:
        pd.DataFrame(mems).groupby(["machine", "variant"]).median(
            numeric_only=True
        ).to_csv(out / "memory.csv")

    for case in df.case.unique():
        for metric in METRICS:
            plot_metric(summ, case, metric, out)
    for metric in ("kops/s", "p99"):
        plot_ratio(cmp, metric, out)
    plot_stall(summ, out)

    pd.set_option("display.width", 200, "display.max_rows", 500)
    if not cmp.empty:
        show = cmp[cmp.metric == "kops/s"].copy()
        show["ebr+ vs ebr"] = ((show.ratio - 1) * 100).map("{:+.1f}%".format)
        show["95% CI"] = show.apply(
            lambda r: f"[{(r.ratio_lo - 1) * 100:+.0f},{(r.ratio_hi - 1) * 100:+.0f}]",
            axis=1,
        )
        show["p"] = show.p.map("{:.3f}".format)
        print(
            show[
                [
                    "machine",
                    "case",
                    "threads",
                    "ebr",
                    "ebr+",
                    "ebr+ vs ebr",
                    "95% CI",
                    "p",
                ]
            ].to_string(index=False, float_format="%.0f")
        )
    print(f"\nreport: {out}")


if __name__ == "__main__":
    main()
