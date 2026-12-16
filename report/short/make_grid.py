#!/usr/bin/env python3
"""The grid figure of the 5-page report, figures/grid.pdf, redrawn from the two panels it was made from.

The final grid.pdf was never committed, and the runs behind it are not in the repository. Its two panels of
10 December are: figures/grid-xl170.pdf and figures/grid-r320.pdf. Both are vector PDFs, so this script reads every
plotted point back from them. It calibrates the logarithmic axes of each subplot on its grid lines and its tick
labels, then maps the vertices of each curve to a throughput and a latency. It draws the same curves as one figure
of three rows, the workloads, and six columns: the xl170, then the r320, each at 1, 3 and 5 replicas.

Usage, from report/short: uv run --with pymupdf --with matplotlib python make_grid.py
"""

from __future__ import annotations

import math
from pathlib import Path

import matplotlib as mpl

mpl.use("pdf")
import matplotlib.pyplot as plt
import pymupdf
from matplotlib.lines import Line2D
from matplotlib.ticker import LogLocator, NullFormatter, ScalarFormatter

HERE = Path(__file__).resolve().parent
PANELS = {"xl170": HERE / "figures/grid-xl170.pdf", "r320": HERE / "figures/grid-r320.pdf"}
OUTPUT = HERE / "figures/grid.pdf"

# The stroke colour of each backend in the panels, rounded to three decimals, and its label.
BACKENDS = {
    (0.165, 0.471, 0.839): "UDP",
    (0.922, 0.408, 0.204): "AF_XDP",
    (0.106, 0.686, 0.478): "RDMA (RoCE)",
    (0.722, 0.525, 0.043): "RDMA (InfiniBand)",
}
GRID_GREY = (0.69, 0.69, 0.69)
WORKLOADS = ["read only", "write only", "50/50 mix"]
REPLICAS = [1, 3, 5]

# Half a point of slack when a vertex or a grid line is matched to the frame of a subplot.
SLACK = 0.5


def rounded(color: tuple[float, ...] | None, digits: int = 3) -> tuple[float, ...] | None:
    """A colour rounded so that it can be looked up in BACKENDS."""
    return tuple(round(c, digits) for c in color) if color else None


def numeric_labels(page: pymupdf.Page) -> list[tuple[float, float, float]]:
    """Every tick label of the page that is a number, as its value and the centre of its box."""
    labels = []

    for block in page.get_text("dict")["blocks"]:
        for line in block.get("lines", []):
            for span in line["spans"]:
                text = span["text"].strip()

                if text.replace(".", "").isdigit():
                    x0, y0, x1, y1 = span["bbox"]
                    labels.append((float(text), (x0 + x1) / 2, (y0 + y1) / 2))

    return labels


def log_axis(pairs: list[tuple[float, float]]) -> tuple[float, float, float]:
    """The map of a logarithmic axis, from (value, position) pairs: a reference value, its position and the scale."""
    (v1, p1), (v2, p2) = min(pairs), max(pairs)
    return v1, p1, (p2 - p1) / (math.log10(v2) - math.log10(v1))


def value(axis: tuple[float, float, float], position: float) -> float:
    """The value at a position of a logarithmic axis."""
    v1, p1, scale = axis
    return 10 ** (math.log10(v1) + (position - p1) / scale)


def inside(rect: pymupdf.Rect, point: pymupdf.Point) -> bool:
    """Whether a point lies in a subplot, with the slack of a line width."""
    return rect.x0 - SLACK <= point.x <= rect.x1 + SLACK and rect.y0 - SLACK <= point.y <= rect.y1 + SLACK


def read_panel(path: Path) -> dict[tuple[int, int], list[tuple[str, bool, list[tuple[float, float]]]]]:
    """The curves of a panel by (row, column): the backend, whether the line is solid, and its points."""
    page = pymupdf.open(path)[0]
    labels = numeric_labels(page)
    drawings = page.get_drawings()

    frames = [d["rect"] for d in drawings if d.get("fill") and 80 < d["rect"].width < 300]
    tops = sorted({round(r.y0, 1) for r in frames})
    lefts = sorted({round(r.x0, 1) for r in frames})
    bottom = max(r.y1 for r in frames)
    left = min(r.x0 for r in frames)
    grid = [it for d in drawings if rounded(d.get("color"), 2) == GRID_GREY for it in d["items"] if it[0] == "l"]

    curves = {}

    for frame in frames:
        row, col = tops.index(round(frame.y0, 1)), lefts.index(round(frame.x0, 1))
        verticals = [it[1].x for it in grid if abs(it[1].x - it[2].x) < 0.01 and inside(frame, it[1])]
        horizontals = [it[1].y for it in grid if abs(it[1].y - it[2].y) < 0.01 and inside(frame, it[1])]

        # The tick labels of a column sit under the bottom row, and those of a row left of the first column.
        x_labels = [(v, x) for v, x, y in labels if y > bottom and frame.x0 - 5 <= x <= frame.x1 + 5]
        y_labels = [(v, y) for v, x, y in labels if x < left and frame.y0 - 5 <= y <= frame.y1 + 5]
        x_axis = log_axis([(v, min(verticals, key=lambda g, x=x: abs(g - x))) for v, x in x_labels])
        y_axis = log_axis([(v, min(horizontals, key=lambda g, y=y: abs(g - y))) for v, y in y_labels])

        found = []

        for d in drawings:
            backend = BACKENDS.get(rounded(d.get("color")))
            items = d["items"]

            # A curve is one path of straight segments; the markers are separate paths of curves.
            if backend is None or not items or any(it[0] != "l" for it in items):
                continue

            vertices = [items[0][1]] + [it[2] for it in items]

            if all(inside(frame, p) for p in vertices):
                solid = d.get("dashes", "").startswith("[]")
                found.append((backend, solid, [(value(x_axis, p.x), value(y_axis, p.y)) for p in vertices]))

        curves[(row, col)] = found

    return curves


def style_axis(ax: plt.Axes, decades: float) -> None:
    """Logarithmic axes with plain tick labels, at the size of the report; a wide range gets fewer ticks."""
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.set_ylim(5, 30000)
    ax.yaxis.set_major_locator(LogLocator(base=10, numticks=6))
    ax.yaxis.set_minor_formatter(NullFormatter())
    subs = (1.0, 3.0) if decades > 1.5 else (1.0, 2.0, 5.0)
    ax.xaxis.set_major_locator(LogLocator(base=10, subs=subs))
    ax.xaxis.set_major_formatter(ScalarFormatter())
    ax.xaxis.set_minor_formatter(NullFormatter())
    ax.tick_params(labelsize=5, length=2, pad=1.5)
    ax.grid(True, which="major", color=GRID_GREY, linewidth=0.3)


# The horizontal extent of each cluster's grid of subplots, as fractions of the figure's width.
EXTENTS = {"xl170": (0.075, 0.49), "r320": (0.545, 0.995)}
TOP, BOTTOM = 0.87, 0.215


def draw(panels: dict[str, dict]) -> None:
    """One figure of three rows and six columns, with one legend under it."""
    plt.rcParams.update({"font.size": 6, "axes.linewidth": 0.4, "pdf.fonttype": 42})
    fig = plt.figure(figsize=(7.0, 2.45))

    for cluster, curves in panels.items():
        left, right = EXTENTS[cluster]
        spec = fig.add_gridspec(3, 3, left=left, right=right, top=TOP, bottom=BOTTOM, wspace=0.12, hspace=0.16)
        axes = spec.subplots(sharex="col", sharey=True)
        fig.text((left + right) / 2, 0.975, cluster, ha="center", va="top", fontsize=7)
        fig.text((left + right) / 2, 0.085, "throughput (kops/s)", ha="center", va="bottom", fontsize=6)

        for (row, col), found in curves.items():
            ax = axes[row][col]
            xs = [x for _, _, points in found for x, _ in points]
            style_axis(ax, math.log10(max(xs) / min(xs)))

            for backend, solid, points in found:
                color = next(c for c, name in BACKENDS.items() if name == backend)
                xs, ys = zip(*points, strict=True)

                if solid:
                    ax.plot(xs, ys, color=color, linewidth=0.7, marker="o", markersize=1.3)
                    peak = max(points)
                    ax.plot(
                        *peak,
                        marker="o",
                        markersize=4,
                        markerfacecolor="none",
                        markeredgecolor="black",
                        markeredgewidth=0.4,
                    )
                else:
                    ax.plot(xs, ys, color=color, linewidth=0.5, linestyle=(0, (2.2, 1.0)))

            if row == 0:
                ax.set_title(f"$n = {REPLICAS[col]}$", fontsize=6, pad=2)

            if col == 0 and cluster == "xl170":
                ax.set_ylabel(WORKLOADS[row], fontsize=5.5, labelpad=1)

    fig.text(0.0, (TOP + BOTTOM) / 2, "latency (µs)", rotation=90, ha="left", va="center", fontsize=6)
    handles = [Line2D([], [], color=c, linewidth=0.9, marker="o", markersize=1.5, label=n) for c, n in BACKENDS.items()]
    handles.append(Line2D([], [], color="black", linewidth=0.7, label="p50"))
    handles.append(Line2D([], [], color="black", linewidth=0.5, linestyle=(0, (2.2, 1.0)), label="p99"))
    handles.append(
        Line2D(
            [],
            [],
            linestyle="none",
            marker="o",
            markersize=4,
            markerfacecolor="none",
            markeredgecolor="black",
            markeredgewidth=0.4,
            label="peak",
        )
    )
    fig.legend(
        handles=handles,
        loc="lower center",
        ncol=len(handles),
        frameon=False,
        fontsize=5.5,
        bbox_to_anchor=(0.5, -0.035),
        handlelength=2.2,
        columnspacing=1.4,
    )
    fig.savefig(OUTPUT, bbox_inches="tight", pad_inches=0.01)


def main() -> None:
    """Reads the two panels, prints the peak of each curve of the mix, and writes the figure."""
    panels = {cluster: read_panel(path) for cluster, path in PANELS.items()}

    for cluster, curves in panels.items():
        for col, n in enumerate(REPLICAS):
            peaks = [f"{b} {max(p)[0]:.1f}" for b, solid, p in curves[(2, col)] if solid]
            print(f"{cluster} n={n} mix peaks: " + ", ".join(peaks))

    draw(panels)
    print(f"wrote {OUTPUT.relative_to(HERE)}")


if __name__ == "__main__":
    main()
