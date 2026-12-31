#!/usr/bin/env python3
"""dashboard.py — render results/*.txt into a self-contained static HTML page.

Parses the plain-text outputs of the repository's own tools (hft_replay
bench / reconstruct / differential summaries) and renders one dashboard
page with: replay throughput per dataset (phase-separated bars),
engine-vs-reference speedup, validation verdict table, and the quartile
decay chart from reconstruct. No external dependencies, no network —
inline CSS/SVG, responsive, opens offline.

Usage: scripts/dashboard.py [--results DIR] [--out FILE] [--title STR]
  --results DIR   directory with bench_*.txt / historical_checks_summary.txt
                  (default: results/)
  --out FILE      output HTML path (default: <results>/dashboard.html)
"""
from __future__ import annotations

import argparse
import datetime
import html
import re
import sys
from pathlib import Path

BENCH_RE = re.compile(
    r"^=== historical workload benchmark: (?P<file>.*) \((?P<events>[\d,]+) events, "
    r"(?P<runs>\d+) runs\) ===$",
    re.M,
)
PHASE_RE = re.compile(
    r"^(?P<phase>parse only|reconstruction|engine predecoded|reference(?: \(1 run\))?|end-to-end replay)\s*:"
    r"\s*(?:median )?(?P<ms>[\d.]+) ms(?: \(spread (?P<spread>[\d.]+)\))? = (?P<rate>[\d,]+) (?P<unit>\w+)"
    r"(?:/sec)?(?P<tail>.*)$",
    re.M,
)
SPEEDUP_RE = re.compile(r"speedup ([\d.]+)x")
SUMMARY_RE = re.compile(
    r"^messages: (?P<msgs>[\d,]+) -> commands: (?P<cmds>[\d,]+) \(accepted (?P<acc>[\d,]+), "
    r"rejected (?P<rej>[\d,]+)\)$",
    re.M,
)
VERDICT_RE = re.compile(r"^VERDICT: (?P<v>PASS|MISMATCH|FAIL|BLOCKED)\b(?P<rest>.*)$", re.M)
AGREE_RE = re.compile(r"^snapshot agreement: (?P<a>[\d,]+)/(?P<t>[\d,]+) = (?P<pct>[\d.]+)%", re.M)
QUARTILE_RE = re.compile(r"agreement by quartile: (.*)", re.M)
IDENT_RE = re.compile(r"identity check: matched (?P<m>[\d,]+) \+ mismatched (?P<x>[\d,]+) = compared (?P<c>[\d,]+)", re.M)


def iname(path: str) -> str:
    """Dataset label from a message filename, e.g. AAPL_..._message_5.csv -> AAPL L5."""
    m = re.search(r"(?i)([A-Z]+)_(\d{4}-\d{2}-\d{2}).*message_(\d)\.csv", path)
    if m:
        return f"{m.group(1)} {m.group(2)} L{m.group(3)}"
    return Path(path).name


def parse_bench(text: str) -> dict | None:
    head = BENCH_RE.search(text)
    if not head:
        return None
    ds = {"name": iname(head.group("file")), "events": int(head.group("events").replace(",", "")),
          "runs": int(head.group("runs")), "phases": {}}
    for m in PHASE_RE.finditer(text):
        phase = m.group("phase")
        rate = int(m.group("rate").replace(",", ""))
        unit = m.group("unit")
        tail = m.group("tail") or ""
        ds["phases"][phase] = {"ms": float(m.group("ms")), "rate": rate, "unit": unit, "tail": tail.strip()}
    sp = SPEEDUP_RE.search(text)
    if sp:
        ds["speedup"] = float(sp.group(1))
    return ds


def parse_summary(text: str) -> dict:
    """Split historical_checks_summary.txt into per-check sections.

    The file carries '### <dataset> — reconstruct|differential' headers.
    Reconstruct data (identity, agreement, quartiles) is kept PER DATASET
    so multiple files do not merge into one list; differential blocks
    become the per-dataset verdict table. The reconstruct section's
    MISMATCH verdict never touches the differential verdicts.
    """
    out = {"datasets": [], "reconstruct": {}}
    lines = text.splitlines()
    cur = None
    label = ""
    section = ""  # 'reconstruct' | 'differential' — from the ### header
    diffs = []
    for ln in lines:
        if ln.startswith("### "):
            cur = None
            head = ln[4:].split(" — ")
            label = head[0].strip()
            section = head[1].strip() if len(head) > 1 else ""
            if section == "differential":
                # Missing counts or a truncated verdict must remain visible.
                cur = dict(label=label, msgs=0, cmds=0, acc=0, rej=0, verdict="BLOCKED",
                           rest="Incomplete differential output")
                diffs.append(cur)
            continue
        if section == "reconstruct":
            rc = out["reconstruct"].setdefault(label, {"identity": None, "agreement": None,
                                                       "quartiles": [], "verdict": None})
            if ln.strip().startswith("(identity check:"):
                m = IDENT_RE.search(ln)
                if m:
                    rc["identity"] = {k: int(m.group(k).replace(",", "")) for k in ("m", "x", "c")}
            elif ln.startswith("snapshot agreement:"):
                m = AGREE_RE.search(ln)
                if m:
                    rc["agreement"] = (int(m.group("a").replace(",", "")), int(m.group("t").replace(",", "")),
                                       float(m.group("pct")))
            elif ln.startswith("agreement by quartile:"):
                for qm in re.finditer(r"Q(\d) (\d+)/(\d+)", ln):
                    rc["quartiles"].append((qm.group(1), int(qm.group(2)), int(qm.group(3))))
            elif ln.startswith("VERDICT:"):
                v = VERDICT_RE.match(ln)
                if v:
                    rc["verdict"] = v.group("v")
            continue
        if section == "differential":
            if ln.startswith("messages: "):
                m = SUMMARY_RE.match(ln)
                if m:
                    cur.update({k: int(m.group(k).replace(",", ""))
                                for k in ("msgs", "cmds", "acc", "rej")})
            elif ln.startswith("VERDICT:"):
                v = VERDICT_RE.match(ln)
                if v:
                    cur["verdict"] = v.group("v")
                    cur["rest"] = v.group("rest").strip()
    for d in diffs:
        if d["verdict"] == "PASS" and not (0 < d["cmds"] <= d["msgs"] and d["acc"] + d["rej"] == d["cmds"]):
            d.update(verdict="BLOCKED", rest="Missing or inconsistent command coverage")
    out["datasets"] = diffs
    return out


def bar(pct: float, color: str) -> str:
    return (f'<div class="bar"><div class="bar-fill" style="width:{min(pct, 100):.2f}%;'
            f"background:{color}\"></div></div>")


def m(v: float) -> str:
    return f"{v / 1e6:.2f} M"


def render(benches: list[dict], summary: dict, title: str, generated_from: str) -> str:
    cards = []
    verdict_rows = []
    now = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")

    for b in benches:
        e2e = b["phases"].get("end-to-end replay", {}).get("rate", 0)
        cards.append(
            f'<div class="card"><h3>{html.escape(b["name"])}</h3>'
            f'<p class="kpi">{m(e2e)} <span>events/sec end-to-end</span></p>'
            f'<p class="sub">{b["events"]:,} events · {b["runs"]} runs · '
            f'{b.get("speedup", 0):.1f}× vs StdOrderBook</p></div>'
        )

    for b in benches:
        ph = b["phases"]
        rows = ""
        for phase, key, color in (
            ("parse only", "parse", "#4c78a8"),
            ("engine predecoded", "engine", "#2ca02c"),
            ("end-to-end replay", "e2e", "#f58518"),
            ("reconstruction", "recon", "#9467bd"),
            ("reference", "ref", "#d62728"),
            ("reference (1 run)", "ref", "#d62728"),
        ):
            p = ph.get(phase)
            if not p:
                continue
            # Scale bars against the fastest measured phase so every bar fits.
            scale = max((p2["rate"] for p2 in ph.values()), default=1)
            pct = p["rate"] / max(scale * 1.15, 1) * 100
            rows += (
                f'<tr><td class="phase">{html.escape(phase)}</td>'
                f'<td class="num">{p["ms"]:.2f} ms</td>'
                f'<td class="num">{p["rate"]:,} {p["unit"]}/s</td>'
                f'<td class="barcell">{bar(pct, color)}</td></tr>'
            )
        cards.append(
            f'<section class="tbl"><h2>{html.escape(b["name"])} — phase-separated throughput</h2>'
            f"<table><thead><tr><th>Phase</th><th>median</th><th>rate</th><th></th></tr></thead>"
            f"<tbody>{rows}</tbody></table>"
            f"<p class=\"note\">Bars are scaled to the fastest measured phase. Engine rate uses commands, "
            f"parse and replay use events. The reference runs the identical command stream.</p></section>"
        )

    for d in summary["datasets"]:
        cls = "ok" if d.get("verdict") == "PASS" else "bad"
        verdict_rows.append(
            f'<tr><td>{html.escape(d.get("label") or str(d["msgs"]) + " msgs")}</td>'
            f'<td class="num">{d["cmds"]:,}</td>'
            f'<td class="num">{d["acc"]:,} / {d["rej"]:,}</td>'
            f'<td><span class="pill {cls}">{d.get("verdict", "?")}</span> '
            f'<span class="sub">{html.escape(d.get("rest", ""))}</span></td></tr>'
        )

    quart = ""
    for rlabel, rc in summary.get("reconstruct", {}).items():
        if not rc["quartiles"]:
            continue
        qrows = "".join(
            f"<tr><td>Q{q}</td><td class=\"num\">{a:,} / {t:,}</td>"
            f'<td class="num">{(a / t * 100 if t else 0):.2f}%</td>'
            f'<td class="barcell">{bar(a / t * 100 if t else 0, "#e45756")}</td></tr>'
            for q, a, t in rc["quartiles"]
        )
        agree = ""
        if rc["agreement"]:
            a0, t0, pct0 = rc["agreement"]
            agree = f" Snapshot agreement {pct0:.2f}% ({a0:,}/{t0:,})."
        quart += (
            f'<section class="tbl"><h2>{html.escape(rlabel)} — reconstruction agreement by quartile</h2>'
            "<table><thead><tr><th>Quartile</th><th>agree / total</th><th>%</th><th></th></tr></thead>"
            f"<tbody>{qrows}</tbody></table>"
            f"<p class=\"note\">Reconstruction {rc['verdict'] or 'incomplete'}.{agree} Reconstruction starts with an empty book. "
            "The feed only describes changes in the visible window. See docs/6_Data_And_Validation.md.</p></section>"
        )

    ident = ""
    for rlabel, rc in summary.get("reconstruct", {}).items():
        if not rc["identity"]:
            continue
        i = rc["identity"]
        ok = i["c"] > 0 and i["m"] + i["x"] == i["c"]
        cls = "ok" if ok else "bad"
        ident += (
            f"<p class=\"note\">{html.escape(rlabel)}: matched {i['m']:,} + mismatched {i['x']:,} "
            f"= compared {i['c']:,} — <span class=\"pill {cls}\">{'consistent' if ok else 'BROKEN'}</span>.</p>"
        )

    return f"""<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{html.escape(title)}</title>
<style>
:root {{ --ink:#1b2733; --mut:#5b6b7a; --line:#e3e9ef; --bg:#f7f9fb; }}
* {{ box-sizing:border-box; }}
body {{ margin:0; font:15px/1.55 system-ui,-apple-system,"Segoe UI",Roboto,sans-serif; color:var(--ink); background:var(--bg); }}
.wrap {{ max-width:960px; margin:0 auto; padding:20px 16px 48px; }}
h1 {{ font-size:clamp(1.3rem,4vw,1.9rem); margin:.2em 0 .3em; }}
h2 {{ font-size:1.05rem; margin:1.6em 0 .5em; }}
h3 {{ margin:0 0 .2em; font-size:1.02rem; }}
.sub {{ color:var(--mut); font-size:.86rem; margin:.1em 0; }}
.note {{ color:var(--mut); font-size:.85rem; margin:.5em 0 .2em; }}
.kpi {{ font-size:1.6rem; font-weight:700; margin:.25em 0 0; }}
.kpi span {{ font-size:.8rem; font-weight:400; color:var(--mut); }}
.cards {{ display:grid; grid-template-columns:repeat(auto-fit,minmax(210px,1fr)); gap:12px; margin:18px 0; }}
.card {{ background:#fff; border:1px solid var(--line); border-radius:10px; padding:14px 16px; }}
.tbl {{ background:#fff; border:1px solid var(--line); border-radius:10px; padding:6px 14px 12px; overflow:hidden; }}
table {{ border-collapse:collapse; width:100%; font-size:.92rem; }}
th {{ text-align:left; color:var(--mut); font-weight:600; font-size:.78rem; text-transform:uppercase;
     letter-spacing:.04em; padding:8px 6px; border-bottom:1px solid var(--line); }}
td {{ padding:7px 6px; border-bottom:1px solid var(--line); vertical-align:middle; }}
tr:last-child td {{ border-bottom:none; }}
.num {{ text-align:right; font-variant-numeric:tabular-nums; white-space:nowrap; }}
.phase {{ white-space:nowrap; }}
.bar {{ height:9px; border-radius:5px; background:#edf1f5; min-width:60px; }}
.bar-fill {{ height:9px; border-radius:5px; }}
.barcell {{ width:34%; }}
.pill {{ display:inline-block; padding:1px 9px; border-radius:99px; font-size:.75rem; font-weight:700; }}
.pill.ok {{ background:#e5f4e8; color:#177245; }}
.pill.bad {{ background:#fdeaea; color:#b3261e; }}
footer {{ color:var(--mut); font-size:.8rem; margin-top:26px; }}
.tablewrap {{ overflow-x:auto; }}
</style></head><body><div class="wrap">
<h1>{html.escape(title)}</h1>
<p class="sub">Generated {now} from {html.escape(generated_from)} — every number below is tool output,
nothing is hand-entered. Regenerate with <code>python3 scripts/dashboard.py --results results</code>.</p>
<div class="cards">{''.join(cards[:4])}</div>
{''.join(cards[4:]) if len(cards) > 4 else ''}
<section class="tbl"><h2>Differential validation — engine vs StdOrderBook on historical commands</h2>
<div class="tablewrap"><table><thead><tr><th>Dataset</th><th>Commands</th><th>accepted / rejected</th><th>Verdict</th></tr></thead>
<tbody>{''.join(verdict_rows)}</tbody></table></div>
<p class="note">A translated cancel can target an order that already traded. The check requires engine and oracle to agree on every command's outcome, trades and resting count.</p></section>
{quart}
{ident}
<footer>hft-matching-engine · validation dashboard · numbers from hft_replay (bench / reconstruct / differential)</footer>
</div></body></html>"""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--results", default="results", help="directory with tool output .txt files")
    ap.add_argument("--out", default=None, help="output HTML (default <results>/dashboard.html)")
    ap.add_argument("--title", default="HFT Matching Engine — Validation Dashboard")
    args = ap.parse_args()

    rdir = Path(args.results)
    if not rdir.is_dir():
        print(f"dashboard: no results directory at {rdir}", file=sys.stderr)
        return 2

    benches = []
    for f in sorted(rdir.glob("bench_*.txt")):
        try:
            b = parse_bench(f.read_text(encoding="utf-8"))
        except OSError as e:
            print(f"dashboard: cannot read {f}: {e}", file=sys.stderr)
            continue
        if b and {"end-to-end replay", "engine predecoded"} <= b["phases"].keys():
            b["_src"] = f.name
            benches.append(b)

    summary = {"datasets": [], "reconstruct": {}}
    sf = rdir / "historical_checks_summary.txt"
    if sf.exists():
        try:
            summary = parse_summary(sf.read_text(encoding="utf-8"))
        except OSError as e:
            print(f"dashboard: cannot read {sf}: {e}", file=sys.stderr)

    if not benches and not summary["datasets"]:
        print("dashboard: no bench_*.txt or summary with datasets found", file=sys.stderr)
        return 3

    out = Path(args.out) if args.out else rdir / "dashboard.html"
    out.parent.mkdir(parents=True, exist_ok=True)
    html_text = render(benches, summary, args.title, str(rdir) + "/")
    out.write_text(html_text, encoding="utf-8")
    n_ds = len(benches)
    n_diff = len(summary["datasets"])
    print(f"dashboard: wrote {out} ({len(html_text) // 1024} KiB, {n_ds} bench datasets, "
          f"{n_diff} differential verdicts)")
    # Echo the parsed numbers so the caller can eyeball them against the sources.
    for b in benches:
        e2e = b["phases"].get("end-to-end replay")
        eng = b["phases"].get("engine predecoded")
        print(f"  {b['name']}: e2e {m(e2e['rate'])} ev/s, engine {m(eng['rate'])} cmds/s, "
              f"speedup {b.get('speedup', 0)}x")
    if sf.exists() and (not n_diff or any(d["verdict"] != "PASS" for d in summary["datasets"])):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
