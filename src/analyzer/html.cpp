#include "html.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <stdexcept>

#include "simulator.h"
#include "whatif.h"

namespace lockwhatif {
namespace {

// Lock names come from the traced program, so they are escaped for a <script> context too.
std::string quoted(const std::string& s) {
  std::string out = "\"";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += static_cast<char>(c);
    } else if (c < 0x20 || c == '<' || c == '>' || c == '&') {
      char b[8];
      std::snprintf(b, sizeof b, "\\u%04x", c);
      out += b;
    } else {
      out += static_cast<char>(c);
    }
  }
  return out + "\"";
}

constexpr std::size_t kDetailSpans = 1200;

// {total, threads: [[hold, wait lock, off CPU]], from, to, spans: [[thread, kind, group, b, e]]}
void write_side(std::ostream& out, const Program& p, SimResult r, std::uint64_t& width) {
  std::vector<std::array<std::uint64_t, 3>> totals(p.threads.size());
  for (const Span& s : r.spans) totals[s.thread][s.kind] += s.end - s.begin;
  std::sort(r.spans.begin(), r.spans.end(),
            [](const Span& a, const Span& b) { return a.begin < b.begin; });
  // A window from the middle of the run, wide enough to show a readable number of spans. Both
  // sides use the same width so that lengths can be compared.
  const std::uint64_t from = r.total_ns / 2;
  auto first = std::lower_bound(r.spans.begin(), r.spans.end(), from,
                                [](const Span& s, std::uint64_t t) { return s.begin < t; });
  if (width == 0) {
    const auto left = static_cast<std::size_t>(r.spans.end() - first);
    width = left > 60 ? (first + 60)->begin - from : r.total_ns - from;
    width = std::max<std::uint64_t>(width, 1000);
  }
  out << "{\"total\":" << r.total_ns << ",\"threads\":[";
  for (std::size_t i = 0; i < totals.size(); ++i)
    out << (i ? "," : "") << '[' << totals[i][0] << ',' << totals[i][1] << ',' << totals[i][2] << ']';
  out << "],\"from\":" << from << ",\"width\":" << width << ",\"spans\":[";
  std::size_t written = 0;
  for (const Span& s : r.spans) {
    if (s.end <= from || s.begin >= from + width || written == kDetailSpans) continue;
    const std::uint32_t g = s.kind == Span::kOffCpu ? 0 : p.locks[s.lock].group;
    out << (written++ ? "," : "") << '[' << s.thread << ',' << int{s.kind} << ',' << g << ','
        << std::max(s.begin, from) - from << ',' << std::min(s.end, from + width) - from << ']';
  }
  out << "]}";
}

constexpr const char* kHead = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>lock-whatif timeline</title>
<style>
:root{color-scheme:light;--surface:#fff;--text:#191919;--muted:#666;--grid:#e4e4e4;--run:#c9c9c9;--hold:#257de0;--wait:#f47230}
@media (prefers-color-scheme:dark){:root{color-scheme:dark;--surface:#191919;--text:#efefef;--muted:#9c9c9c;--grid:#333;--run:#555;--hold:#338ced;--wait:#e76624}}
body{margin:0 auto;max-width:1060px;padding:28px 20px 60px;background:var(--surface);color:var(--text);font:15px/1.5 system-ui,sans-serif}
h1{font-size:22px;margin:0 0 4px}h2{font-size:16px;margin:32px 0 2px}p{margin:0 0 10px;color:var(--muted)}
.legend{display:flex;gap:18px;flex-wrap:wrap;margin:18px 0 0;font-size:13px}
.legend i{display:inline-block;width:12px;height:12px;border-radius:3px;margin-right:6px;vertical-align:-1px}
svg{display:block;width:100%;height:auto}svg text{fill:var(--muted);font-size:12px}
table{border-collapse:collapse;font-size:13px;margin-top:8px;font-variant-numeric:tabular-nums}
th,td{padding:4px 14px 4px 0;text-align:right;border-bottom:1px solid var(--grid)}th:first-child,td:first-child{text-align:left}
#tip{position:fixed;pointer-events:none;display:none;background:var(--text);color:var(--surface);padding:5px 9px;border-radius:5px;font-size:12px;max-width:360px}
summary{cursor:pointer;margin-top:28px}
.off{background:transparent;border:1px solid var(--muted);box-sizing:border-box}
</style></head><body>
<h1 id="title"></h1><p id="sub"></p>
<div class="legend"><span><i style="background:var(--hold)"></i>holding a lock</span><span><i style="background:var(--wait)"></i>waiting for a lock</span><span><i style="background:var(--run)"></i>running without a lock</span><span><i class="off"></i>off the CPU (blank)</span></div>
<div id="charts"></div>
<details><summary>Whole run, per thread</summary><div id="table"></div></details>
<div id="tip"></div>
<script>const D=)HTML";

constexpr const char* kTail = R"HTML(;
const $=id=>document.getElementById(id),NS="http://www.w3.org/2000/svg";
const ms=v=>(v/1e6).toFixed(1)+" ms",us=v=>(v/1e3).toFixed(1)+" µs";
$("title").textContent=(D.now.total/D.then.total).toFixed(2)+"x faster if half the work under \""+D.lock+"\" moved out of the lock";
$("sub").textContent=D.exe+": "+ms(D.now.total)+" now, "+ms(D.then.total)+" with the change. Both are replays of the recording.";
const names=["holding ","waiting for "],fills=["var(--hold)","var(--wait)"];
function el(n,a,p){const e=document.createElementNS(NS,n);for(const k in a)e.setAttribute(k,a[k]);p.appendChild(e);return e}
function tip(e,text){const t=$("tip");t.textContent=text;t.style.display="block";
 t.style.left=Math.min(e.clientX+12,innerWidth-t.offsetWidth-8)+"px";t.style.top=e.clientY+14+"px"}
function chart(side,label){
 const h=document.createElement("h2");h.textContent=label;$("charts").appendChild(h);
 const p=document.createElement("p");p.textContent=us(side.width)+" from the middle of the run";$("charts").appendChild(p);
 const n=side.threads.length,row=26,L=70,W=1020,H=n*row+24,x=t=>L+t/side.width*(W-L-6);
 const s=el("svg",{viewBox:`0 0 ${W} ${H}`,role:"img","aria-label":label},$("charts"));
 for(let i=0;i<=5;i++){const X=x(side.width*i/5);el("line",{x1:X,x2:X,y1:0,y2:n*row,stroke:"var(--grid)"},s);
  el("text",{x:X,y:H-6,"text-anchor":i==5?"end":i?"middle":"start"},s).textContent=us(side.width*i/5)}
 for(let t=0;t<n;t++){el("text",{x:0,y:t*row+17},s).textContent=t?"thread "+t:"main";
  el("rect",{x:L,y:t*row+4,width:W-L-6,height:row-8,fill:"var(--run)"},s)}
 for(const k of [2,0,1])for(const [t,kind,g,b,e] of side.spans){if(kind!=k)continue;
  const off=kind==2,r=el("rect",{x:x(b),y:t*row+(off?3:4),width:Math.max(x(e)-x(b)-(off?0:1),.6),height:row-(off?6:8),rx:off?0:2,fill:off?"var(--surface)":fills[kind]},s);
  r.addEventListener("mousemove",v=>tip(v,(off?"off the CPU":names[kind]+D.groups[g])+", "+us(e-b)+" in view"));
  r.addEventListener("mouseleave",()=>$("tip").style.display="none")}
}
chart(D.now,"As recorded");chart(D.then,"Half the work moved out");
const T=document.createElement("table"),row=(c,tag)=>{const r=T.insertRow();for(const v of c){const d=document.createElement(tag);d.textContent=v;r.appendChild(d)}};
row(["thread","holding, now","waiting, now","off CPU, now","holding, changed","waiting, changed","off CPU, changed"],"th");
D.now.threads.forEach((a,i)=>row([i?"thread "+i:"main",...a.map(ms),...D.then.threads[i].map(ms)],"td"));
$("table").appendChild(T);
</script></body></html>
)HTML";

}  // namespace

void write_html(const Program& program, std::uint32_t group, const std::filesystem::path& file,
                int cores) {
  SimOptions sim;
  sim.cores = cores;
  sim.timeline = true;
  std::ofstream out(file);
  out << kHead << "{\"exe\":" << quoted(program.exe.substr(program.exe.rfind('/') + 1))
      << ",\"lock\":" << quoted(program.groups.at(group)) << ",\"groups\":[";
  for (std::size_t i = 0; i < program.groups.size(); ++i)
    out << (i ? "," : "") << quoted(program.groups[i]);
  std::uint64_t width = 0;
  out << "],\"now\":";
  write_side(out, program, simulate(program, sim), width);
  out << ",\"then\":";
  write_side(out, program, simulate(apply_change(program, {Change::kMoveOut, group, 0.5, 0}), sim),
             width);
  out << '}' << kTail;
  out.close();
  if (!out) throw std::runtime_error("cannot write " + file.string());
}

}  // namespace lockwhatif
