#!/usr/bin/env python3
"""SVG charts from a sqlio_bench JSON file (roadmap M4.5; docs/benchmarks).

Writes two static charts beside the JSON, for README.md and docs/benchmarks:

- <stem>-writers.svg: transactions per second of the concurrent-writer
  workloads by thread count, sqlio against SQLite (grouped bars);
- <stem>-ratios.svg: sqlio's rate over SQLite's for every workload, on a
  logarithmic scale around 1x (bars left of 1x: slower, right: faster);
- with --baseline OTHER.json, <stem>-compare.svg: each workload's ratio then
  (grey dot) and now (blue dot) on the same scale, joined, the two values
  written beside (a workload new since has its dot alone).

Standard library only. Colours: the validated default categorical slots 1
(blue, sqlio) and 2 (orange, SQLite) on a white surface; values and labels
in text inks, a legend for the two series, and every bar labelled with its
value (the orange's contrast on white is below 3:1).

Usage: python tools/bench_charts.py RESULT.json [--title TEXT] [--baseline BASELINE.json]
"""

import argparse
import json
import math
import pathlib
from xml.sax.saxutils import escape

SURFACE = "#ffffff"
TEXT = "#191919"
TEXT_SECONDARY = "#666666"
GRID = "#e6e6e6"
OURS = "#257de0"    # categorical slot 1
THEIRS = "#f47230"  # categorical slot 2
BEFORE = "#8c8c8c"  # the baseline in the comparison: a recessive grey, named in the legend
FONT = "font-family=\"-apple-system, Segoe UI, Helvetica, Arial, sans-serif\""


def ours_of(workload):
    """This engine's measurements: "sqlio", or "sqlite_mt" in results from before the rename (2026-12-23)."""
    return workload["sqlio"] if "sqlio" in workload else workload["sqlite_mt"]


def bar_path(x, y, width, height, radius=4, horizontal=False):
    """A bar with 4px rounded corners at its data end, square at the baseline."""
    r = min(radius, width / 2, height / 2) if not horizontal else min(radius, height / 2, width / 2)
    if r <= 0:
        return f'M{x},{y}h{width}v{height}h{-width}z'
    if horizontal:  # baseline on the left, data end on the right
        return (f'M{x},{y}h{width - r}a{r},{r} 0 0 1 {r},{r}v{height - 2 * r}'
                f'a{r},{r} 0 0 1 {-r},{r}h{-(width - r)}z')
    return (f'M{x},{y + height}v{-(height - r)}a{r},{r} 0 0 1 {r},{-r}h{width - 2 * r}'
            f'a{r},{r} 0 0 1 {r},{r}v{height - r}z')


def svg(width, height, body, title):
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
            f'viewBox="0 0 {width} {height}" role="img" aria-label="{escape(title)}">\n'
            f'<title>{escape(title)}</title>\n'
            f'<rect width="{width}" height="{height}" fill="{SURFACE}"/>\n{body}</svg>\n')


def text(x, y, content, size=12, color=TEXT, anchor="start", weight="normal"):
    return (f'<text x="{x:.1f}" y="{y:.1f}" {FONT} font-size="{size}" fill="{color}" '
            f'text-anchor="{anchor}" font-weight="{weight}">{escape(content)}</text>\n')


def nice_ceiling(value):
    if value <= 0:
        return 1
    exponent = 10 ** math.floor(math.log10(value))
    for step in (1, 2, 2.5, 5, 10):
        if value <= step * exponent:
            return step * exponent
    return 10 * exponent


def compact(value):
    if value >= 1_000_000:
        return f"{value / 1_000_000:.1f}M"
    if value >= 10_000:
        return f"{value / 1000:.0f}k"
    return f"{value:,.0f}"


def writers_chart(data, title):
    groups = []
    for w in data["workloads"]:
        if w["name"].startswith("writers, disjoint rows"):
            threads = int(w["name"].split(",")[2].split()[0])  # "writers, disjoint rows, N thread(s)"
            groups.append((threads, ours_of(w)["median_ops_per_second"], w["sqlite"]["median_ops_per_second"]))
    groups.sort()
    width, height = 720, 360
    left, right, top, bottom = 64, 24, 72, 48
    plot_w, plot_h = width - left - right, height - top - bottom
    # Round ticks: 4 to 6 steps of a nice size, the lowest top above the tallest bar.
    peak = max(max(o, t) for _, o, t in groups) * 1.08
    steps, step = min(((n, nice_ceiling(peak / n)) for n in (4, 5, 6)), key=lambda c: (c[0] * c[1], c[0]))
    top_value = step * steps
    body = text(left, 28, title, size=15, weight="600")
    body += text(left, 48, "Transactions per second, every commit durable; higher is better", size=12, color=TEXT_SECONDARY)
    # Legend, above the plot.
    lx = width - right - 190
    for i, (name, color) in enumerate((("sqlio", OURS), ("SQLite", THEIRS))):
        x = lx + i * 100
        body += f'<rect x="{x}" y="38" width="12" height="12" rx="2" fill="{color}"/>\n'
        body += text(x + 18, 48, name, size=12)
    # Grid and y axis.
    for i in range(steps + 1):
        value = step * i
        y = top + plot_h - plot_h * i / steps
        body += f'<line x1="{left}" y1="{y:.1f}" x2="{width - right}" y2="{y:.1f}" stroke="{GRID}" stroke-width="1"/>\n'
        body += text(left - 8, y + 4, compact(value), size=11, color=TEXT_SECONDARY, anchor="end")
    group_w = plot_w / len(groups)
    bar_w = min(48, group_w * 0.32)
    for g, (threads, ours, theirs) in enumerate(groups):
        cx = left + group_w * (g + 0.5)
        for k, (value, color) in enumerate(((ours, OURS), (theirs, THEIRS))):
            x = cx - bar_w - 1 + k * (bar_w + 2)  # a 2px gap between the pair
            h = plot_h * value / top_value
            y = top + plot_h - h
            body += f'<path d="{bar_path(x, y, bar_w, h)}" fill="{color}"/>\n'
            body += text(x + bar_w / 2, y - 6, compact(value), size=11, anchor="middle")
        body += text(cx, top + plot_h + 20, f"{threads} thread{'s' if threads > 1 else ''}", size=12, anchor="middle")
    body += f'<line x1="{left}" y1="{top + plot_h}" x2="{width - right}" y2="{top + plot_h}" stroke="{TEXT_SECONDARY}" stroke-width="1"/>\n'
    return svg(width, height, body, title)


def ratios_chart(data, title):
    rows = [(w["name"], ours_of(w)["median_ops_per_second"] / w["sqlite"]["median_ops_per_second"])
            for w in data["workloads"]]
    label_w, width = 290, 720
    row_h, top, bottom = 26, 72, 40
    height = top + row_h * len(rows) + bottom
    plot_left, plot_right = label_w, width - 64
    lo, hi = 0.01, 10.0  # the log scale's ends
    span = math.log10(hi) - math.log10(lo)

    def x_of(ratio):
        ratio = min(max(ratio, lo), hi)
        return plot_left + (plot_right - plot_left) * (math.log10(ratio) - math.log10(lo)) / span

    body = text(16, 28, title, size=15, weight="600")
    body += text(16, 48, "sqlio's rate divided by SQLite's (log scale): right of 1x faster, left slower", size=12,
                 color=TEXT_SECONDARY)
    for tick in (0.01, 0.1, 1, 10):
        x = x_of(tick)
        body += f'<line x1="{x:.1f}" y1="{top - 6}" x2="{x:.1f}" y2="{top + row_h * len(rows)}" stroke="{GRID}" stroke-width="1"/>\n'
        body += text(x, top + row_h * len(rows) + 18, f"{tick:g}x", size=11, color=TEXT_SECONDARY, anchor="middle")
    one = x_of(1)
    for i, (name, ratio) in enumerate(rows):
        y = top + row_h * i
        body += text(label_w - 10, y + row_h / 2 + 4, name, size=12, anchor="end")
        bar_h = row_h - 8
        x_end = x_of(ratio)
        if ratio >= 1:
            body += f'<path d="{bar_path(one, y + 4, max(x_end - one, 1), bar_h, horizontal=True)}" fill="{OURS}"/>\n'
            body += text(x_end + 6, y + row_h / 2 + 4, f"{ratio:.2f}x", size=11)
        else:  # drawn from its end to the 1x baseline, rounded at the data end (left)
            w = max(one - x_end, 1)
            r = min(4, bar_h / 2, w / 2)
            path = (f'M{one},{y + 4}h{-(w - r)}a{r},{r} 0 0 0 {-r},{r}v{bar_h - 2 * r}'
                    f'a{r},{r} 0 0 0 {r},{r}h{w - r}z')
            body += f'<path d="{path}" fill="{THEIRS}"/>\n'
            body += text(x_end - 6, y + row_h / 2 + 4, f"{ratio:.2f}x", size=11, anchor="end")
    body += f'<line x1="{one:.1f}" y1="{top - 6}" x2="{one:.1f}" y2="{top + row_h * len(rows)}" stroke="{TEXT}" stroke-width="1"/>\n'
    return svg(width, height, body, title)


def ratio_of(workload):
    return ours_of(workload)["median_ops_per_second"] / workload["sqlite"]["median_ops_per_second"]


def compare_chart(baseline, current, title):
    """Each workload's ratio to SQLite in the baseline and now (a dumbbell per row)."""
    before = {w["name"]: ratio_of(w) for w in baseline["workloads"]}
    rows = [(w["name"], before.get(w["name"]), ratio_of(w)) for w in current["workloads"]]
    label_w, width = 290, 800
    row_h, top, bottom = 26, 84, 40
    height = top + row_h * len(rows) + bottom
    plot_left, plot_right = label_w, width - 170
    lo, hi = 0.01, 10.0
    span = math.log10(hi) - math.log10(lo)

    def x_of(ratio):
        ratio = min(max(ratio, lo), hi)
        return plot_left + (plot_right - plot_left) * (math.log10(ratio) - math.log10(lo)) / span

    body = text(16, 28, title, size=15, weight="600")
    body += text(16, 48, "sqlio's rate divided by SQLite's (log scale), at the baseline and now; right of 1x faster",
                 size=12, color=TEXT_SECONDARY)
    for i, (name, color) in enumerate((("baseline", BEFORE), ("now", OURS))):
        x = 16 + i * 110
        body += f'<circle cx="{x + 6}" cy="{62}" r="5" fill="{color}"/>\n'
        body += text(x + 16, 66, name, size=12)
    for tick in (0.01, 0.1, 1, 10):
        x = x_of(tick)
        body += f'<line x1="{x:.1f}" y1="{top - 6}" x2="{x:.1f}" y2="{top + row_h * len(rows)}" stroke="{GRID}" stroke-width="1"/>\n'
        body += text(x, top + row_h * len(rows) + 18, f"{tick:g}x", size=11, color=TEXT_SECONDARY, anchor="middle")
    one = x_of(1)
    body += f'<line x1="{one:.1f}" y1="{top - 6}" x2="{one:.1f}" y2="{top + row_h * len(rows)}" stroke="{TEXT}" stroke-width="1"/>\n'
    for i, (name, then, now) in enumerate(rows):
        y = top + row_h * i + row_h / 2
        body += text(label_w - 10, y + 4, name, size=12, anchor="end")
        x_now = x_of(now)
        if then is not None:
            x_then = x_of(then)
            body += f'<line x1="{x_then:.1f}" y1="{y:.1f}" x2="{x_now:.1f}" y2="{y:.1f}" stroke="{BEFORE}" stroke-width="2"/>\n'
            body += f'<circle cx="{x_then:.1f}" cy="{y:.1f}" r="5" fill="{BEFORE}" stroke="{SURFACE}" stroke-width="2"/>\n'
            values = f"{then:.2f}x \u2192 {now:.2f}x"
        else:
            values = f"new: {now:.2f}x"
        body += f'<circle cx="{x_now:.1f}" cy="{y:.1f}" r="5" fill="{OURS}" stroke="{SURFACE}" stroke-width="2"/>\n'
        body += text(plot_right + 16, y + 4, values, size=11)
    return svg(width, height, body, title)


def write_svg(path, content):
    with open(path, "w", encoding="utf-8", newline="\n") as f:  # LF on every platform
        f.write(content)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("json_file")
    parser.add_argument("--title", default="")
    parser.add_argument("--baseline", help="an earlier result: also write <stem>-compare.svg")
    args = parser.parse_args()
    path = pathlib.Path(args.json_file)
    data = json.loads(path.read_text(encoding="utf-8"))
    suffix = f" ({args.title})" if args.title else ""
    stem = path.with_suffix("")
    write_svg(stem.parent / f"{stem.name}-writers.svg",
        writers_chart(data, f"Concurrent writers on disjoint rows{suffix}"))
    write_svg(stem.parent / f"{stem.name}-ratios.svg",
        ratios_chart(data, f"sqlio against SQLite {data['sqlite']}{suffix}"))
    print(f"wrote {stem.name}-writers.svg and {stem.name}-ratios.svg in {stem.parent}")
    if args.baseline:
        baseline = json.loads(pathlib.Path(args.baseline).read_text(encoding="utf-8"))
        write_svg(stem.parent / f"{stem.name}-compare.svg",
            compare_chart(baseline, data, f"sqlio against SQLite, the baseline and now{suffix}"))
        print(f"wrote {stem.name}-compare.svg in {stem.parent}")


if __name__ == "__main__":
    main()
