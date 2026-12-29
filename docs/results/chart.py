"""Draws docs/img/validation.svg: every random program, simulated and estimated on paper."""
import csv
import math
import pathlib

here = pathlib.Path(__file__).parent
rows = [r for f in ("1", "101", "201") for r in csv.DictReader(open(here / f"random-{f}.csv"))]
W, H, L, T, S = 860, 560, 64, 70, 430
low, high = 0.9, 6.5
pos = lambda v: (math.log(max(v, low)) - math.log(low)) / (math.log(high) - math.log(low)) * S
x = lambda v, left: left + pos(v)
y = lambda v: T + S - pos(v)
S = 360
panels = [(L, "Simulated by lock-whatif", "predicted", "#257de0"),
          (L + S + 60, "Estimated on paper", "paper", "#f47230")]
H = T + S + 62
out = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" font-family="system-ui,sans-serif" font-size="12">',
       f'<rect width="{W}" height="{H}" fill="#fff"/>',
       f'<text x="16" y="26" font-size="16" font-weight="600" fill="#191919">Predicted against measured speedup, {len(rows)} random programs with one lock fixed</text>']
for left, title, column, color in panels:
    out.append(f'<text x="{left}" y="{T-14}" font-size="13" font-weight="600" fill="#191919">{title}</text>')
    for v in (1, 1.5, 2, 3, 4, 6):
        out.append(f'<line x1="{x(v,left):.1f}" x2="{x(v,left):.1f}" y1="{T}" y2="{T+S}" stroke="#e4e4e4"/>')
        out.append(f'<line x1="{left}" x2="{left+S}" y1="{y(v):.1f}" y2="{y(v):.1f}" stroke="#e4e4e4"/>')
        out.append(f'<text x="{x(v,left):.1f}" y="{T+S+18}" text-anchor="middle" fill="#666">{v}x</text>')
        out.append(f'<text x="{left-8}" y="{y(v)+4:.1f}" text-anchor="end" fill="#666">{v}x</text>')
    out.append(f'<line x1="{left}" y1="{T+S}" x2="{left+S}" y2="{T}" stroke="#666"/>')
    out.append(f'<text x="{left+S/2}" y="{T+S+42}" text-anchor="middle" fill="#666">measured</text>')
    for r in rows:
        out.append(f'<circle cx="{x(float(r["measured"]),left):.1f}" cy="{y(float(r[column])):.1f}" r="5" fill="{color}" stroke="#fff" stroke-width="1.5"/>')
out.append(f'<text x="{L+8}" y="{T+32}" fill="#666">above the line: too optimistic</text>')
out.append("</svg>")
(here.parent / "img" / "validation.svg").write_text("\n".join(out) + "\n")
