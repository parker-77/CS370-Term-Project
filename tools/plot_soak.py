#!/usr/bin/env python3
"""plot_soak.py SOAK_DIR: draw a soak's footprint and latency as SVG.
   plot_soak.py --bench BENCH_DIR: draw make pollbench's results (evaluation #4).

Reads (from SOAK_DIR, as soak48.sh writes them):
  samples.tsv     every 60 s: epoch name pid rss_kb fds write_bytes zombies cpu_ticks
  phases.txt      start end idle|loaded cpu_busy_pct            (optional)
  faults.txt      wall epoch name pid log_line: the injected kills (optional)
  heartbeats.txt  the product's own heartbeat lines, with RSS     (optional)
  latency.tsv     epoch phase metric type ms                      (optional)
Writes SOAK_DIR/plots/rss.svg, cpu.svg and latency.svg (if latency.tsv exists).

With --bench, reads BENCH_DIR/idle.tsv and latency-<mode>-<idle|loaded>.tsv
(tools/pollbench.sh) and writes plots/bench-latency.svg and bench-idle.svg.

Standard library only, so it runs on the Pi at the end of the soak. This is
evaluation tooling, never part of the box's core path. Exit: 0 ok, 1 bad or
missing input (the file is named), 2 usage.
"""
import math
import os
import re
import sys
from datetime import datetime
from xml.sax.saxutils import escape

PROCS = ["bouquetd", "logd", "logicd", "scaled", "pird"]
METRICS = ["detect-pird", "detect-scaled", "store", "durable"]
W = 960          # svg width
LM, RM = 84, 24  # plot margins inside a panel
PANEL_H = 150
LEAK_PAD_KB = 64  # the leak threshold: RSS panels never zoom in closer than this

# Reference palette (dataviz skill), light and dark. Every rule carries literal
# colors: viewers built on librsvg (most Linux image viewers) do not support
# CSS custom properties, and var() there leaves everything black.
LIGHT = dict(surface="#fcfcfb", text="#0b0b0b", text2="#52514e", muted="#8a8984", grid="#e4e3df",
             band="#efeeea", s1="#2a78d6", s2="#eb6834", s3="#1baf7a", s4="#eda100")
DARK = dict(surface="#1a1a19", text="#f0efec", text2="#c3c2b7", muted="#8a8984", grid="#33332f",
            band="#262624", s1="#3987e5", s2="#d95926", s3="#199e70", s4="#c98500")


def style_rules(c):
    line = "stroke-width: 2; stroke-linejoin: round"
    return "\n".join([
        f"  .bg {{ fill: {c['surface']}; }}",
        f"  text {{ font: 12px system-ui, -apple-system, sans-serif; fill: {c['text2']}; }}",
        f"  .title {{ font-size: 14px; font-weight: 600; fill: {c['text']}; }}",
        f"  .grid {{ stroke: {c['grid']}; stroke-width: 1; }}",
        f"  .axis {{ stroke: {c['muted']}; stroke-width: 1; }}",
        f"  .band {{ fill: {c['band']}; }}",
        f"  .kill {{ stroke: {c['muted']}; stroke-width: 1.5; stroke-dasharray: 4 3; }}",
    ] + [f"  .s{k} {{ stroke: {c['s' + str(k)]}; fill: none; {line}; }}" for k in range(1, 5)] + [
        f"  .d2 {{ fill: {c['s2']}; stroke: {c['surface']}; stroke-width: 2; }}",
    ] + [f"  .k{k} {{ fill: {c['s' + str(k)]}; }}" for k in range(1, 5)] + [
        f"  .bar {{ fill: {c['s1']}; }}",
    ])


STYLE = ("\n<style>\n" + style_rules(LIGHT) +
         "\n  @media (prefers-color-scheme: dark) {\n" + style_rules(DARK) + "\n  }\n</style>")


class BadInput(Exception):
    pass


def read_rows(path, ncols, header):
    """Tab-separated rows with at least ncols fields; None if the file is absent."""
    if not os.path.exists(path):
        return None
    rows = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for i, line in enumerate(f):
            if header and i == 0:
                continue
            line = line.rstrip("\n")
            if not line:
                continue
            fields = line.split("\t")
            if len(fields) < ncols:
                raise BadInput(f"{path}:{i + 1}: expected {ncols} fields, got {len(fields)}")
            rows.append(fields)
    return rows


def num(s):
    try:
        return float(s)
    except ValueError:
        return None


def nice_ticks(lo, hi, n=4):
    span = hi - lo
    if span <= 0:
        return [lo]
    raw = span / n
    mag = 10 ** math.floor(math.log10(raw))
    step = min((m * mag for m in (1, 2, 2.5, 5, 10) if m * mag >= raw), default=raw)
    t = math.ceil(lo / step) * step
    out = []
    while t <= hi + step * 1e-9:
        out.append(round(t, 10))
        t += step
    return out


def fmt(v):
    return f"{v:.0f}" if abs(v) >= 100 or v == int(v) else f"{v:.2g}"


class Panel:
    """One plot area: data coords -> svg coords, with gridlines and axes."""

    def __init__(self, y0, x_lo, x_hi, y_lo, y_hi, xlog=False, width=W, x0=0):
        self.top, self.bot = y0 + 28, y0 + PANEL_H - 26
        self.left, self.right = x0 + LM, x0 + width - RM
        self.x_lo, self.x_hi, self.y_lo, self.y_hi, self.xlog = x_lo, x_hi, y_lo, y_hi, xlog
        self.out = []

    def fx(self, x):
        lo, hi = self.x_lo, self.x_hi
        if self.xlog:
            x, lo, hi = math.log10(x), math.log10(lo), math.log10(hi)
        return self.left + (x - lo) / (hi - lo or 1) * (self.right - self.left)

    def fy(self, y):
        return self.bot - (y - self.y_lo) / (self.y_hi - self.y_lo or 1) * (self.bot - self.top)

    def frame(self, title, xlabel, xticks, yticks):
        o = self.out
        o.append(f'<text class="title" x="{self.left}" y="{self.top - 10}">{escape(title)}</text>')
        for t in yticks:
            y = self.fy(t)
            o.append(f'<line class="grid" x1="{self.left}" x2="{self.right}" y1="{y:.1f}" y2="{y:.1f}"/>')
            o.append(f'<text x="{self.left - 6}" y="{y + 4:.1f}" text-anchor="end">{fmt(t)}</text>')
        o.append(f'<line class="axis" x1="{self.left}" x2="{self.right}" y1="{self.bot}" y2="{self.bot}"/>')
        for t in xticks:
            x = self.fx(t)
            o.append(f'<text x="{x:.1f}" y="{self.bot + 16}" text-anchor="middle">{fmt(t)}</text>')
        if xlabel:
            o.append(f'<text x="{self.right}" y="{self.bot + 16}" text-anchor="end">{escape(xlabel)}</text>')

    def band(self, x1, x2, tip):
        a, b = self.fx(max(x1, self.x_lo)), self.fx(min(x2, self.x_hi))
        if b > a:
            self.out.append(f'<rect class="band" x="{a:.1f}" y="{self.top}" width="{b - a:.1f}" '
                            f'height="{self.bot - self.top}"><title>{escape(tip)}</title></rect>')

    def vline(self, x, label):
        if self.x_lo <= x <= self.x_hi:
            xx = self.fx(x)
            self.out.append(f'<line class="kill" x1="{xx:.1f}" x2="{xx:.1f}" y1="{self.top}" y2="{self.bot}">'
                            f'<title>{escape(label)}</title></line>')
            self.out.append(f'<text x="{xx + 4:.1f}" y="{self.top + 12}">{escape(label)}</text>')

    def line(self, pts, cls, tip, step=False):
        if not pts:
            return
        d = []
        for i, (x, y) in enumerate(pts):
            X, Y = self.fx(x), self.fy(y)
            if i == 0:
                d.append(f"M{X:.1f},{Y:.1f}")
            elif step:
                d.append(f"H{X:.1f}V{Y:.1f}")
            else:
                d.append(f"L{X:.1f},{Y:.1f}")
        self.out.append(f'<path class="{cls}" d="{" ".join(d)}"><title>{escape(tip)}</title></path>')

    def dots(self, pts, tips):
        for (x, y), tip in zip(pts, tips):
            self.out.append(f'<circle class="d2" cx="{self.fx(x):.1f}" cy="{self.fy(y):.1f}" r="5">'
                            f'<title>{escape(tip)}</title></circle>')


def legend(o, x, y, items):
    for cls, label in items:
        o.append(f'<rect class="{cls}" x="{x}" y="{y - 9}" width="12" height="12" rx="2"/>')
        o.append(f'<text x="{x + 17}" y="{y + 1}">{escape(label)}</text>')
        x += 24 + 7 * len(label)


def svg(path, height, body, title):
    with open(path, "w", encoding="utf-8") as f:
        f.write(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{height}" '
                f'viewBox="0 0 {W} {height}" role="img" aria-label="{escape(title)}">\n')
        f.write(f"<title>{escape(title)}</title>{STYLE}\n")
        f.write(f'<rect class="bg" width="{W}" height="{height}"/>\n')
        f.write("\n".join(body))
        f.write("\n</svg>\n")


def heartbeat_rss(path):
    """{name: [(epoch, rss_kb, pid)]} from the product's heartbeat lines."""
    out = {}
    if not os.path.exists(path):
        return out
    pat = re.compile(r"heartbeat: ([a-z]+) pid (\d+) .*?rss (\d+) kB")
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = pat.search(line)
            if not m:
                continue
            try:
                t = datetime.fromisoformat(line.split(" ", 1)[0]).timestamp()
            except ValueError:
                continue
            out.setdefault(m.group(1), []).append((t, int(m.group(3)), m.group(2)))
    return out


def by_pid(rows, col):
    """Per pid, in order: [(epoch, value)] for numeric values of column col."""
    runs = {}
    for r in rows:
        v = num(r[col]) if col < len(r) else None
        if v is not None and r[2].isdigit():
            runs.setdefault(r[2], []).append((float(r[0]), v))
    return runs


def time_panels(d, samples, phases, faults, hb, t0, t1, kind, hz):
    body, y = [], 0
    hours = lambda t: (t - t0) / 3600.0
    x_hi = max(hours(t1), 1e-3)
    unit = "RSS (kB)" if kind == "rss" else "CPU (% of one core)"
    body.append(f'<text class="title" x="{LM}" y="20">{unit} per process; x = hours since the soak started</text>')
    legend(body, LM, 42, [("k1", "sampled every 60 s (a restart starts a new line)")] +
           ([("k2", "product heartbeat")] if kind == "rss" else []))
    body.append(f'<text x="{LM}" y="62">shaded band = loaded CPU phase; dashed line = injected kill</text>')
    y = 66
    for name in PROCS:
        rows = [r for r in samples if r[1] == name]
        if not rows:
            continue
        if kind == "rss":
            runs = by_pid(rows, 3)
        else:
            runs = {}
            for pid, pts in by_pid(rows, 7).items():
                runs[pid] = [((a[0] + b[0]) / 2, 100.0 * (b[1] - a[1]) / ((b[0] - a[0]) * hz))
                             for a, b in zip(pts, pts[1:]) if b[0] > a[0]]
        dots = hb.get(name, []) if kind == "rss" else []
        vals = [v for pts in runs.values() for _, v in pts] + [v for _, v, _ in dots]
        if kind == "rss":
            lo, hi = (min(vals), max(vals)) if vals else (0, 1)
            pad = max(LEAK_PAD_KB, 0.1 * (hi - lo))
            y_lo, y_hi = max(0, lo - pad), hi + pad
        else:
            y_lo, y_hi = 0, max(1.0, max(vals, default=0) * 1.1)
        p = Panel(y, 0, x_hi, y_lo, y_hi)
        for r in phases:
            if r[2] == "loaded":
                p.band(hours(float(r[0])), hours(float(r[1])), f"loaded phase, CPU {r[3]}% busy")
        note = "  (y axis zoomed: not from 0)" if kind == "rss" and y_lo > 0 else ""
        p.frame(f"{name}{note}", "",
                nice_ticks(0, x_hi, 8), nice_ticks(y_lo, y_hi, 4))
        for f in faults:
            if f[2] == name:
                p.vline(hours(float(f[1])), f"kill -9 {name}")
        for pid, pts in runs.items():
            if pts:
                first, last = pts[0][1], pts[-1][1]
                p.line([(hours(t), v) for t, v in pts], "s1",
                       f"{name} pid {pid}: {len(pts)} points, first {fmt(first)}, last {fmt(last)}")
        p.dots([(hours(t), v) for t, v, _ in dots],
               [f"{name} pid {pid} heartbeat: rss {v} kB" for _, v, pid in dots])
        body += p.out
        y += PANEL_H
    svg(os.path.join(d, "plots", f"{kind}.svg"), y + 8, body,
        f"{unit} per process over the soak")


def latency_plot(d, lat):
    groups = {}
    for r in lat:
        v = num(r[4])
        if v is not None and v > 0 and r[1] in ("idle", "loaded"):
            groups.setdefault((r[2], r[1]), []).append(v)
    allv = [v for vs in groups.values() for v in vs]
    lo = 10 ** math.floor(math.log10(min(allv))) if allv else 0.1
    hi = 10 ** math.ceil(math.log10(max(allv))) if allv else 1000
    if hi <= lo:
        hi = lo * 10
    body = [f'<text class="title" x="{LM}" y="20">Latency distributions (empirical CDF: fraction of '
            f'samples at or below x), idle vs loaded CPU</text>']
    half = W // 2
    for i, m in enumerate(METRICS):
        x0, y0 = (i % 2) * half, 40 + (i // 2) * (PANEL_H + 40)
        p = Panel(y0, lo, hi, 0, 1, xlog=True, width=half, x0=x0)
        p.frame(f"{m}: ms, log scale", "",
                [10 ** k for k in range(int(math.log10(lo)), int(math.log10(hi)) + 1)], [0, 0.5, 1])
        items = []
        for phase, cls, key in (("idle", "s1", "k1"), ("loaded", "s2", "k2")):
            vs = sorted(groups.get((m, phase), []))
            items.append((key, f"{phase} n={len(vs)}"))
            if vs:
                pts = [(vs[0], 0)] + [(v, (j + 1) / len(vs)) for j, v in enumerate(vs)]
                p.line(pts, cls, f"{m} {phase}: n={len(vs)}, median {fmt(vs[len(vs) // 2])} ms, "
                       f"max {fmt(vs[-1])} ms", step=True)
        body += p.out
        legend(body, x0 + LM, y0 + PANEL_H + 8, items)
    svg(os.path.join(d, "plots", "latency.svg"), 40 + 2 * (PANEL_H + 40), body,
        "Latency distributions, idle vs loaded CPU")


def bench_modes(d):
    """Modes in run order, from idle.tsv (first column)."""
    rows = read_rows(os.path.join(d, "idle.tsv"), 7, header=True)
    if not rows:
        raise BadInput(f"{os.path.join(d, 'idle.tsv')}: missing or empty")
    return rows


def bench_latency(d, modes):
    """Detection-latency CDF per mode: one panel with the CPU idle, one loaded."""
    if len(modes) > 4:
        raise BadInput("more than 4 modes: the latency plot has 4 colors")
    groups, allv = {}, []
    for m in modes:
        for cpu in ("idle", "loaded"):
            rows = read_rows(os.path.join(d, f"latency-{m}-{cpu}.tsv"), 6, header=True) or []
            vs = sorted(v for v in (num(r[3]) for r in rows if r[5] != "missed") if v and v > 0)
            groups[(m, cpu)] = (vs, sum(1 for r in rows if r[5] == "missed"))
            allv += vs
    lo = 10 ** math.floor(math.log10(min(allv))) if allv else 1
    hi = 10 ** math.ceil(math.log10(max(allv))) if allv else 1000
    if hi <= lo:
        hi = lo * 10
    half = W // 2
    body = [f'<text class="title" x="{LM}" y="20">PIR detection latency, interrupts vs polling '
            f'(empirical CDF: fraction of pulses detected within x ms)</text>']
    for i, cpu in enumerate(("idle", "loaded")):
        x0 = i * half
        p = Panel(40, lo, hi, 0, 1, xlog=True, width=half, x0=x0)
        p.frame(f"CPU {cpu}: ms, log scale", "",
                [10 ** k for k in range(int(math.log10(lo)), int(math.log10(hi)) + 1)], [0, 0.5, 1])
        items = []
        for j, m in enumerate(modes):
            vs, missed = groups[(m, cpu)]
            items.append((f"k{j + 1}", f"{m} n={len(vs)}" + (f", {missed} missed" if missed else "")))
            if vs:
                pts = [(vs[0], 0)] + [(v, (k + 1) / len(vs)) for k, v in enumerate(vs)]
                p.line(pts, f"s{j + 1}", f"{m}, CPU {cpu}: n={len(vs)}, median {fmt(vs[len(vs) // 2])} ms, "
                       f"max {fmt(vs[-1])} ms", step=True)
        body += p.out
        for j, (cls, label) in enumerate(items):
            legend(body, x0 + LM, 40 + PANEL_H + 8 + 18 * j, [(cls, label)])
    svg(os.path.join(d, "plots", "bench-latency.svg"), 40 + PANEL_H + 8 + 18 * len(modes) + 10, body,
        "PIR detection latency, interrupts vs polling")


def bench_idle(d, rows):
    """Idle cost per mode: wakeups/s (log scale) and CPU %, each its own bar chart."""
    body = [f'<text class="title" x="{LM}" y="20">pird idle cost per mode (line held inactive)</text>']
    bar_h, gap, y = 22, 10, 40
    for col, title, logx in ((3, "wakeups per second (log scale)", True), (2, "CPU, % of one core", False)):
        vals = [max(num(r[col]) or 0, 0) for r in rows]
        top = max(vals + [1e-9])
        body.append(f'<text class="title" x="{LM}" y="{y + 14}">{title}</text>')
        y += 26
        left, right = LM + 40, W - RM - 90
        lo = 0.1 if logx else 0
        hi = 10 ** math.ceil(math.log10(max(top, 1))) if logx else top * 1.1
        for r, v in zip(rows, vals):
            if logx:
                frac = 0 if v <= lo else (math.log10(v) - math.log10(lo)) / (math.log10(hi) - math.log10(lo))
            else:
                frac = v / hi if hi > 0 else 0
            wbar = max(frac * (right - left), 1)
            body.append(f'<text x="{left - 8}" y="{y + 15}" text-anchor="end">{escape(r[0])}</text>')
            body.append(f'<rect class="bar" x="{left}" y="{y}" width="{wbar:.1f}" height="{bar_h}" rx="4">'
                        f'<title>{escape(r[0])}: {escape(r[col])}</title></rect>')
            body.append(f'<text x="{left + wbar + 6:.1f}" y="{y + 15}">{escape(r[col])}</text>')
            y += bar_h + gap
        y += 16
    svg(os.path.join(d, "plots", "bench-idle.svg"), y, body, "pird idle cost per mode")


def bench_main(d):
    rows = bench_modes(d)
    os.makedirs(os.path.join(d, "plots"), exist_ok=True)
    bench_latency(d, [r[0] for r in rows])
    bench_idle(d, rows)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--bench":
        try:
            bench_main(sys.argv[2])
        except (BadInput, OSError, ValueError) as e:
            print(f"plot_soak: {e}", file=sys.stderr)
            return 1
        print(f"plot_soak: plots in {os.path.join(sys.argv[2], 'plots')}")
        return 0
    if len(sys.argv) != 2:
        print("usage: plot_soak.py SOAK_DIR | plot_soak.py --bench BENCH_DIR", file=sys.stderr)
        return 2
    d = sys.argv[1]
    try:
        samples = read_rows(os.path.join(d, "samples.tsv"), 8, header=True)
        if not samples:
            raise BadInput(f"{os.path.join(d, 'samples.tsv')}: missing or empty")
        phases = read_rows(os.path.join(d, "phases.txt"), 4, header=False) or []
        faults = read_rows(os.path.join(d, "faults.txt"), 4, header=True) or []
        lat = read_rows(os.path.join(d, "latency.tsv"), 5, header=True)
        for r in samples:
            if num(r[0]) is None:
                raise BadInput(f"samples.tsv: bad epoch {r[0]!r}")
        hz = os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 100
        t0 = min([float(r[0]) for r in samples] + [float(r[0]) for r in phases])
        t1 = max([float(r[0]) for r in samples] + [float(r[1]) for r in phases])
        hb = heartbeat_rss(os.path.join(d, "heartbeats.txt"))
        os.makedirs(os.path.join(d, "plots"), exist_ok=True)
        time_panels(d, samples, phases, faults, hb, t0, t1, "rss", hz)
        time_panels(d, samples, phases, faults, hb, t0, t1, "cpu", hz)
        if lat is None:
            print("plot_soak: no latency.tsv; latency.svg skipped")
        else:
            latency_plot(d, lat)
    except (BadInput, OSError, ValueError) as e:
        print(f"plot_soak: {e}", file=sys.stderr)
        return 1
    print(f"plot_soak: plots in {os.path.join(d, 'plots')}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
