#!/usr/bin/env python3
"""Render the architecture diagram to SVG (stdlib only, no dependencies).

The diagram mirrors docs/diagrams/architecture.mmd; GitHub renders the
mermaid source inline in architecture.md, this script provides a static
image for other contexts.

Usage: python3 scripts/gen_architecture_svg.py > docs/diagrams/architecture.svg
"""
import sys

FONT = "Helvetica, Arial, sans-serif"
MONO = "Menlo, Monaco, monospace"

BOX_FILL = "#eef4fb"
BOX_STROKE = "#2c5f8a"
ACCENT = "#1f4e79"
GRAY = "#555555"
ARROW = "#2c5f8a"
LABEL_BG = "#ffffff"

ELEMENTS = []


def box(x, y, w, h, lines, fontsize=13, fill=BOX_FILL, stroke=BOX_STROKE,
        mono=False):
    ELEMENTS.append(
        f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="8" '
        f'fill="{fill}" stroke="{stroke}" stroke-width="1.6"/>')
    ty = y + h / 2 - (len(lines) - 1) * (fontsize + 3) / 2 + fontsize * 0.36
    for i, line in enumerate(lines):
        family = MONO if mono else FONT
        ELEMENTS.append(
            f'<text x="{x + w/2}" y="{ty + i * (fontsize + 3)}" '
            f'font-family="{family}" font-size="{fontsize}" fill="#1a1a1a" '
            f'text-anchor="middle">{line}</text>')


def group_box(x, y, w, h, title):
    ELEMENTS.append(
        f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="10" '
        f'fill="none" stroke="#9db8d2" stroke-width="1.2" '
        f'stroke-dasharray="5,4"/>')
    ELEMENTS.append(
        f'<text x="{x + 12}" y="{y + 20}" font-family="{FONT}" '
        f'font-size="13" fill="{ACCENT}" font-weight="bold">{title}</text>')


def arrow(x1, y1, x2, y2, label=None, lx=None, ly=None):
    ELEMENTS.append(
        f'<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{ARROW}" '
        f'stroke-width="1.8"/>')
    ELEMENTS.append(
        f'<polygon points="{x2},{y2} {x2-9},{y2-5} {x2-9},{y2+5}" '
        f'fill="{ARROW}"/>')
    if label is not None:
        lx = lx if lx is not None else (x1 + x2) / 2
        ly = ly if ly is not None else (y1 + y2) / 2
        ELEMENTS.append(
            f'<rect x="{lx - len(label) * 3.4 - 6}" y="{ly - 12}" '
            f'width="{len(label) * 6.8 + 12}" height="20" fill="{LABEL_BG}"/>')
        ELEMENTS.append(
            f'<text x="{lx}" y="{ly + 3}" font-family="{FONT}" '
            f'font-size="12" fill="{GRAY}" text-anchor="middle">{label}</text>')


def main():
    W, H = 1040, 560

    # --- groups -----------------------------------------------------------
    group_box(30, 60, 170, 380, "Clients")
    group_box(250, 40, 420, 430, "Core (matching engine)")
    group_box(730, 60, 270, 380, "Market data (Phase 4)")

    # --- clients ----------------------------------------------------------
    box(60, 100, 110, 60, ["Trader A"], mono=True)
    box(60, 210, 110, 60, ["Trader B"], mono=True)
    box(60, 310, 110, 60, ["Trader C"], mono=True)

    # --- core -------------------------------------------------------------
    box(300, 80, 320, 90, ["MatchingEngine<Book>", "id / sequence · mutex",
                           "symbol routing"], fontsize=12.5)
    box(300, 230, 300, 70, ["OrderBook \"AAPL\"", "(reference)"], fontsize=12)
    box(310, 330, 320, 70, ["FastOrderBook \"MSFT\"", "(optimized)"],
        fontsize=12)

    # --- market data ------------------------------------------------------
    box(760, 110, 210, 90, ["MarketDataPublisher", "bounded client queues"],
        fontsize=12.5)
    box(760, 300, 210, 90, ["FeedHandler", "decode · book reconstruction"],
        fontsize=12.5)

    # --- arrows -----------------------------------------------------------
    # clients -> engine
    arrow(170, 130, 300, 130)
    arrow(170, 340, 300, 340)
    arrow(170, 240, 300, 240, "submit / cancel", 235, 206)

    # engine -> publisher (bridge events + trades via ITradeSink)
    arrow(620, 110, 758, 110, "events + trades", 689, 96)

    # engine -> books
    arrow(380, 170, 380, 228, "match", 428, 196)
    arrow(610, 170, 610, 328, "match", 658, 246)

    # publisher -> feed handler
    arrow(865, 200, 865, 298, "TCP, length-delimited", 918, 246)

    # --- footer note ------------------------------------------------------
    ELEMENTS.append(
        f'<text x="30" y="{H - 20}" font-family="{FONT}" font-size="12" '
        f'fill="{GRAY}">Simplified exchange matching engine — price-time '
        'priority, continuous matching, GTC/IOC/FOK, streamed market data '
        'without snapshot/replay.</text>')

    print('<?xml version="1.0" encoding="UTF-8"?>')
    print(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" '
          f'height="{H}" viewBox="0 0 {W} {H}">')
    print('<rect width="100%" height="100%" fill="#ffffff"/>')
    for element in ELEMENTS:
        print(element)
    print('</svg>')


if __name__ == "__main__":
    sys.exit(main())
