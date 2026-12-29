"""Draws docs/img/validation.svg from the result files in this directory."""
import json
import pathlib
import re

here = pathlib.Path(__file__).parent
data = json.loads((here / "validation.json").read_text())
rows = [(r["program"], r["change"], r["predicted"], r["measured"], r["error_pct"]) for r in data["results"]]
for line in (here / "leveldb.txt").read_text().splitlines():
    m = re.match(r"(\d+)\s+\d+ ms\s+\d+ ms\s+([\d.]+)x\s+([\d.]+)x\s+([-+][\d.]+)%", line)
    if m:
        rows.append((f"LevelDB, {m[1]} threads", "16 cache shards", float(m[3]), float(m[2]), float(m[4])))

W, LEFT, ROW, TOP = 860, 300, 34, 78
right = W - 40
top = 6.0
x = lambda v: LEFT + (v - 1) / (top - 1) * (right - LEFT)
H = TOP + ROW * len(rows) + 34
out = [
    f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" font-family="system-ui,sans-serif" font-size="13">',
    f'<rect width="{W}" height="{H}" fill="#ffffff"/>',
    '<text x="16" y="26" font-size="16" font-weight="600" fill="#191919">Predicted and measured speedup from fixing one lock</text>',
    f'<circle cx="22" cy="48" r="5" fill="#257de0"/><text x="33" y="52" fill="#666">predicted from a recording of the slow version</text>',
    f'<circle cx="346" cy="48" r="5" fill="#f47230"/><text x="357" y="52" fill="#666">measured after making the change</text>',
]
for v in range(1, 7):
    out.append(f'<line x1="{x(v):.1f}" x2="{x(v):.1f}" y1="{TOP-8}" y2="{H-28}" stroke="#e4e4e4"/>')
    out.append(f'<text x="{x(v):.1f}" y="{H-10}" text-anchor="middle" fill="#666">{v}x</text>')
for i, (name, change, p, m, error) in enumerate(rows):
    y = TOP + i * ROW + 10
    out.append(f'<text x="16" y="{y+4}" fill="#191919">{name}<tspan fill="#666">  {change}</tspan></text>')
    out.append(f'<line x1="{x(p):.1f}" x2="{x(m):.1f}" y1="{y}" y2="{y}" stroke="#c9c9c9" stroke-width="2"/>')
    out.append(f'<circle cx="{x(m):.1f}" cy="{y}" r="6" fill="#f47230" stroke="#fff" stroke-width="2"/>')
    out.append(f'<circle cx="{x(p):.1f}" cy="{y}" r="6" fill="#257de0" stroke="#fff" stroke-width="2"/>')
    out.append(f'<text x="{max(x(p), x(m))+12:.1f}" y="{y+4}" fill="#666">{error:+.0f}%</text>')
out.append("</svg>")
(here.parent / "img" / "validation.svg").write_text("\n".join(out) + "\n")
