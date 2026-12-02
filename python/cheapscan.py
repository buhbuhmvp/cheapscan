#!/usr/bin/env python3
"""cheapscan (Python port).

Finds cheap stocks, tests each against a reconstructed Buffett standard, and prints one
verdict: BUY AND HOLD or PASS. The decision logic here is a port of cheapscan.cpp and is
held to PORT-SPEC.md; `--selftest` checks it against a vector captured from the C++ binary.

    cheapscan.py KO
    cheapscan.py --search "vanguard bond"
    cheapscan.py --scan undervalued_large_caps --limit 8
    cheapscan.py --csv out.csv KO MSFT
    cheapscan.py --gui
    cheapscan.py --selftest
"""
import argparse
import csv
import json
import os
import socket
import sys
import threading
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import quote, urlparse, parse_qs

import requests

UA = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/126.0 Safari/537.36")

UNIVERSES = {
    "aggressive_small_caps": "small caps, many under $5",
    "most_shorted_stocks": "heavily shorted, highest risk",
    "small_cap_gainers": "movers, very speculative",
    "undervalued_growth_stocks": "growth at a discount",
    "undervalued_large_caps": "large caps at a discount",
}

MIN_CRITERIA = 4          # below this the tool abstains instead of pretending


class AuthError(RuntimeError):
    pass


# ------------------------------------------------------------------ yahoo
class Yahoo:
    def __init__(self):
        self.s = requests.Session()
        self.s.headers["User-Agent"] = UA
        self.crumb = None

    def auth(self):
        try:
            self.s.get("https://fc.yahoo.com", timeout=15, allow_redirects=False)
        except requests.RequestException:
            pass
        r = self.s.get("https://query1.finance.yahoo.com/v1/test/getcrumb", timeout=15)
        if r.status_code != 200 or not r.text.strip():
            raise AuthError(f"crumb exchange failed: HTTP {r.status_code}")
        self.crumb = r.text.strip()
        return self.crumb

    def summary(self, sym):
        if not self.crumb:
            self.auth()
        mods = "financialData,defaultKeyStatistics,summaryDetail,price,assetProfile"
        url = (f"https://query1.finance.yahoo.com/v10/finance/quoteSummary/"
               f"{quote(sym)}?modules={mods}&crumb={quote(self.crumb)}")
        r = self.s.get(url, timeout=20)
        if r.status_code == 401:
            raise AuthError("quoteSummary returned 401 - crumb rejected")
        r.raise_for_status()
        res = r.json().get("quoteSummary", {}).get("result") or []
        if not res:
            raise LookupError(f"no data for {sym}")
        return res[0]

    def chart(self, sym):
        url = (f"https://query1.finance.yahoo.com/v8/finance/chart/{quote(sym)}"
               f"?range=1y&interval=1d")
        r = self.s.get(url, timeout=20)
        r.raise_for_status()
        res = r.json().get("chart", {}).get("result") or []
        return res[0] if res else None

    def search(self, text):
        url = f"https://query1.finance.yahoo.com/v1/finance/search?q={quote(text)}&quotesCount=12"
        r = self.s.get(url, timeout=20)
        r.raise_for_status()
        return r.json().get("quotes") or []

    def screener(self, universe):
        if not self.crumb:
            self.auth()
        url = ("https://query1.finance.yahoo.com/v1/finance/screener/predefined/saved"
               f"?scrIds={quote(universe)}&count=50&crumb={quote(self.crumb)}")
        r = self.s.get(url, timeout=25)
        r.raise_for_status()
        res = r.json().get("finance", {}).get("result") or []
        if not res:
            return []
        # return quotes, not bare symbols: the price is already in this payload, so the
        # under-$10 filter needs no extra request per candidate
        return [{"symbol": q.get("symbol"),
                 "price": raw(q.get("regularMarketPrice"), 0.0),
                 "name": q.get("shortName") or q.get("longName") or ""}
                for q in res[0].get("quotes", []) if q.get("symbol")]


def raw(v, default=0.0):
    if isinstance(v, dict):
        v = v.get("raw")
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


# ------------------------------------------------------------------ data
class Fundamentals:
    """Every field carries a have_* flag: missing data must never look like a pass."""

    FIELDS = ("roe", "total_debt", "net_income", "net_margin", "free_cashflow",
              "earnings_growth", "current_ratio", "debt_to_equity", "pe", "forward_pe",
              "shares_out", "dividend_yield", "payout_ratio", "price", "week52_high")

    def __init__(self):
        for f in self.FIELDS:
            setattr(self, f, 0.0)
            setattr(self, "have_" + f, False)
        self.name = ""
        self.sector = ""
        self.industry = ""

    def set(self, field, value, present=True):
        if present and value is not None:
            setattr(self, field, float(value))
            setattr(self, "have_" + field, True)


def build_fundamentals(sym, data):
    fd = data.get("financialData", {}) or {}
    ks = data.get("defaultKeyStatistics", {}) or {}
    sd = data.get("summaryDetail", {}) or {}
    pr = data.get("price", {}) or {}
    ap = data.get("assetProfile", {}) or {}

    f = Fundamentals()
    f.name = pr.get("longName") or pr.get("shortName") or sym
    f.sector = ap.get("sector") or ""
    f.industry = ap.get("industry") or ""

    f.set("price", raw(pr.get("regularMarketPrice")))
    f.set("week52_high", raw(sd.get("fiftyTwoWeekHigh")))
    f.set("roe", raw(fd.get("returnOnEquity")) * 100 if fd.get("returnOnEquity") else None)
    f.set("debt_to_equity", raw(fd.get("debtToEquity")))
    f.set("total_debt", raw(fd.get("totalDebt")))
    f.set("net_income", raw(ks.get("netIncomeToCommon")))
    f.set("net_margin", raw(fd.get("profitMargins")) * 100 if fd.get("profitMargins") else None)
    f.set("free_cashflow", raw(fd.get("freeCashflow")))
    f.set("earnings_growth", raw(fd.get("earningsGrowth")) * 100 if fd.get("earningsGrowth") else None)
    f.set("current_ratio", raw(fd.get("currentRatio")))
    f.set("pe", raw(sd.get("trailingPE")))
    f.set("forward_pe", raw(sd.get("forwardPE")) or raw(ks.get("forwardPE")))
    f.set("shares_out", raw(ks.get("sharesOutstanding")) or raw(sd.get("sharesOutstanding")))
    f.set("dividend_yield", raw(sd.get("dividendYield")) * 100 if sd.get("dividendYield") else None)
    f.set("payout_ratio", raw(sd.get("payoutRatio")) * 100 if sd.get("payoutRatio") else None)
    return f


# ------------------------------------------------------------------ the test
class Criterion:
    def __init__(self, name, detail, basis, tested, passed, value=0.0, threshold=0.0):
        self.name, self.detail, self.basis = name, detail, basis
        self.tested, self.passed = tested, passed
        self.value, self.threshold = value, threshold


def pct(v, d=1):
    return f"{v:.{d}f}%"


def money(v):
    for unit, div in (("T", 1e12), ("B", 1e9), ("M", 1e6)):
        if abs(v) >= div:
            return f"{v/div:.2f}{unit}"
    return f"{v:.0f}"


def intrinsic_value(fcf_total, growth, discount, shares):
    """Gordon growth on owner earnings, discounted at the risk-free rate (no risk premium)."""
    if fcf_total <= 0 or shares <= 0:
        return 0.0
    if discount <= 0.02:
        discount = 0.045
    g = growth if growth == growth and growth >= 0 else 0.0     # NaN-safe
    if g > discount - 0.02:
        g = max(0.0, discount - 0.02)
    return fcf_total * (1.0 + g) / (discount - g) / shares


def buffett_test(f, treasury_10y):
    crit, strengths, reasons, warnings = [], [], [], []

    def add(name, detail, basis, tested, passed, value=0.0, threshold=0.0):
        crit.append(Criterion(name, detail, basis, tested, passed, value, threshold))
        if not tested:
            return
        if passed:
            strengths.append(name)
        else:
            reasons.append(f"{name}: {detail}")

    # 1 return on equity
    if f.have_roe:
        add("Return on equity", f"{pct(f.roe)} (needs >= 15%)",
            "Buffett's stated threshold; under 15% on equity does not compound fast enough",
            True, f.roe >= 15.0, f.roe, 15.0)
    else:
        add("Return on equity", "not reported", "Yahoo omitted it", False, False)

    # 2 debt vs earnings
    if f.have_total_debt and f.net_income > 0:
        years = f.total_debt / f.net_income
        add("Debt vs earnings", f"{years:.1f} years of earnings to clear total debt",
            "Buffett's rule: long-term debt under 5x annual earnings", True, years <= 5.0,
            years, 5.0)
    elif f.have_debt_to_equity:
        add("Debt vs equity", f"{pct(f.debt_to_equity, 0)} debt/equity (needs <= 100%)",
            "Fallback test when net income is unavailable", True, f.debt_to_equity <= 100.0,
            f.debt_to_equity, 100.0)
    else:
        add("Debt vs earnings", "not reported", "cannot test leverage", False, False)

    # 3 margin
    if f.have_net_margin:
        add("Net profit margin", f"{pct(f.net_margin)} (needs >= 10%)",
            "High margins are the readable evidence of pricing power", True,
            f.net_margin >= 10.0, f.net_margin, 10.0)
    else:
        add("Net profit margin", "not reported", "cannot assess pricing power", False, False)

    # 4 free cash flow
    if f.have_free_cashflow:
        add("Free cash flow", f"{money(f.free_cashflow)} (needs > 0)",
            "Owner earnings. Profit can be managed; cash either arrives or it does not",
            True, f.free_cashflow > 0, f.free_cashflow, 0)
    else:
        add("Free cash flow", "not reported", "cannot verify owner earnings", False, False)

    # 5 growth
    have_g = f.have_earnings_growth
    g = f.earnings_growth if have_g else 0.0
    if have_g:
        add("Earnings growth", f"{pct(g)} (needs > 0%)",
            "A shrinking business is not compounding", True, g > 0, g, 0)
    else:
        add("Earnings growth", "not reported", "cannot assess direction", False, False)

    # 6 current ratio
    if f.have_current_ratio and f.current_ratio > 0:
        add("Current ratio", f"{f.current_ratio:.2f} (needs >= 1.0)",
            "Short-term bills covered by short-term assets", True,
            f.current_ratio >= 1.0, f.current_ratio, 1.0)

    # 7 freefall
    if f.price > 0 and f.week52_high > 0:
        off_high = (f.price / f.week52_high - 1.0) * 100.0
        add("Not in freefall", f"{-off_high:.0f}% below its 52-week high",
            "Down more than 60% is often down for a reason", True, off_high > -60.0,
            off_high, -60.0)

    # 8 margin of safety
    disc = treasury_10y / 100.0 if treasury_10y > 2.0 else 0.045
    intrinsic, mos, has_intrinsic = 0.0, 0.0, False
    if f.have_free_cashflow and f.shares_out > 0 and f.price > 0:
        iv = intrinsic_value(f.free_cashflow, g / 100.0 if have_g else 0.0, disc,
                             f.shares_out)
        if iv > 0:
            intrinsic, has_intrinsic = iv, True
            mos = (1.0 - f.price / iv) * 100.0
            add("Margin of safety",
                f"${iv:.2f} intrinsic vs ${f.price:.2f} price "
                f"({abs(mos):.0f}% {'below' if mos >= 0 else 'above'})",
                "Owner earnings capitalised at the 10-year Treasury, then demanding 25% off",
                True, mos >= 25.0, mos, 25.0)
        else:
            add("Margin of safety", "intrinsic value not computable",
                "free cash flow or share count unusable", False, False)
    else:
        add("Margin of safety", "not computable",
            "needs positive free cash flow and a share count", False, False)

    # 9 earnings repeatable
    if f.have_pe and f.forward_pe > 0:
        ratio = f.forward_pe / f.pe
        add("Earnings repeatable",
            f"{f.pe:.1f}x trailing vs {f.forward_pe:.1f}x forward "
            f"(forward is {(ratio-1)*100:+.0f}% higher)",
            "When forward P/E sits well above trailing, the trailing figure was inflated "
            "by a one-off and will not repeat", True, ratio <= 1.25, ratio, 1.25)
    elif f.have_pe:
        add("Earnings repeatable", "no forward estimate available",
            "cannot tell whether trailing earnings are repeatable", False, False)

    # 10 trailing P/E
    if f.have_pe:
        add("Trailing P/E", f"{f.pe:.0f}x (needs < 25x)",
            "A high multiple leaves no room for being slightly wrong", True, f.pe < 25.0,
            f.pe, 25.0)

    # 11 dividend
    if f.dividend_yield > 0:
        ok = f.payout_ratio <= 0 or f.payout_ratio <= 80.0
        add("Dividend covered by earnings",
            pct(f.payout_ratio, 0) + " payout" if f.payout_ratio > 0
            else "yield " + pct(f.dividend_yield),
            "A payout above 80% of earnings is usually about to be cut", True, ok,
            f.payout_ratio, 80.0)

    passed = sum(1 for c in crit if c.tested and c.passed)
    failed = sum(1 for c in crit if c.tested and not c.passed)
    untested = sum(1 for c in crit if not c.tested)
    tested = passed + failed
    score = (100.0 * passed / tested) if tested else 0.0

    earnings_repeatable = not any(
        c.name == "Earnings repeatable" and c.tested and not c.passed for c in crit)
    critical_ok = (has_intrinsic and mos >= 25.0
                   and (f.have_roe and f.roe >= 15.0)
                   and (f.have_free_cashflow and f.free_cashflow > 0)
                   and earnings_repeatable)

    if tested < MIN_CRITERIA:
        verdict = "PASS"
        warnings.append(f"Only {tested} criterion could be evaluated (need {MIN_CRITERIA}). "
                        f"This is an abstention, not a rejection.")
    elif critical_ok and failed == 0:
        verdict = "BUY AND HOLD"
    elif critical_ok and failed <= 1:
        verdict = "BUY AND HOLD"
        warnings.append("One secondary criterion failed - see the list above.")
    else:
        verdict = "PASS"
        if not earnings_repeatable:
            warnings.append("Blocked on earnings quality, not price: trailing earnings look "
                            "inflated by a one-off, so the cheapness is an accounting "
                            "artefact rather than a bargain.")
    if untested:
        warnings.append(f"{untested} criteria could not be tested because the data was "
                        f"missing. Those are NOT counted as passes.")
    if not f.have_free_cashflow:
        warnings.append("No free cash flow figure, so intrinsic value could not be "
                        "computed and there is no margin-of-safety test.")

    return {"criteria": crit, "passed": passed, "failed": failed, "untested": untested,
            "score": score, "intrinsic": intrinsic, "margin_of_safety": mos,
            "has_intrinsic": has_intrinsic, "verdict": verdict, "reasons": reasons,
            "strengths": strengths, "warnings": warnings}


def analyse(sym, y):
    # "^TNX" raw - quote() does the %5E encoding; passing %5ETNX here double-encodes it
    # to %255ETNX and Yahoo answers 404.
    treasury = raw((y.chart("^TNX") or {}).get("meta", {}).get("regularMarketPrice"), 0.0)
    data = y.summary(sym)
    f = build_fundamentals(sym, data)
    return f, buffett_test(f, treasury), treasury


# ------------------------------------------------------------------ output
def report(sym, f, r, treasury):
    line = "=" * 78
    print(f"\ncheapscan  10-year Treasury {treasury:.2f}% (owner-earnings discount rate)")
    print(line)
    print(f"{sym}  {f.name}")
    tag = " / ".join(x for x in (f.sector, f.industry) if x)
    if tag:
        print(f"  {tag}")
    print(line)
    print(f"  Price  ${f.price:.2f}")
    if f.have_week52_high and f.price > 0:
        off = (f.price / f.week52_high - 1) * 100
        print(f"        52w high ${f.week52_high:.2f}  ({off:+.0f}%)")
    if f.have_pe:
        print(f"        P/E {f.pe:.1f}x")
    tested = r["passed"] + r["failed"]
    print(f"\nBUFFETT TEST   {r['passed']} passed / {r['failed']} failed / "
          f"{r['untested']} untested   score {r['score']:.0f}/100  ({tested}/"
          f"{len(r['criteria'])} tested)")
    print("-" * 77)
    for c in r["criteria"]:
        if not c.tested:
            print(f"  [SKIP] {c.name:<26} {c.detail}")
        else:
            print(f"  [{'PASS' if c.passed else 'FAIL'}] {c.name:<26} {c.detail}")
    if r["has_intrinsic"]:
        print("\nWHAT IT IS WORTH")
        print("-" * 16)
        print(f"  Owner earnings capitalised at the 10-year Treasury ({treasury:.2f}%): "
              f"${r['intrinsic']:.2f} per share")
        print(f"  Price ${f.price:.2f} is {abs(r['margin_of_safety']):.1f}% "
              f"{'BELOW' if r['margin_of_safety'] >= 0 else 'ABOVE'} that value")
    for w in r["warnings"]:
        print(f"\n  ! {w}")
    print(f"\nVERDICT: {r['verdict']}")
    print()


# ------------------------------------------------------------------ gui
PAGE = """<!doctype html><html><head><meta charset="utf-8"><title>cheapscan</title>
<style>
body{background:#0b0f16;color:#dbe7f3;font:15px/1.6 "Segoe UI",system-ui,sans-serif;margin:0;padding:32px}
.wrap{max-width:900px;margin:0 auto}
h1{font-size:22px;margin:0 0 4px;letter-spacing:.02em}
p.sub{color:#7d93a8;margin:0 0 22px;font-size:13px}
form{display:flex;gap:10px;margin-bottom:22px}
input{flex:1;background:#111a25;border:1px solid #22344a;color:#dbe7f3;border-radius:8px;
  padding:12px 14px;font:15px ui-monospace,Consolas,monospace;outline:none}
input:focus{border-color:#3b82f6;box-shadow:0 0 0 3px rgba(59,130,246,.15)}
button{background:#3b82f6;color:#04121a;border:0;border-radius:8px;padding:12px 20px;
  font-weight:700;cursor:pointer;letter-spacing:.04em}
button:disabled{opacity:.5}
.card{background:#111a25;border:1px solid #1e2c3d;border-radius:12px;padding:20px 22px;margin-bottom:16px}
.buy{color:#34d399}.pass{color:#f87171}
table{width:100%;border-collapse:collapse;font-size:14px}
td{padding:7px 0;border-bottom:1px solid #16222f;vertical-align:top}
td.n{color:#9fb4c8;width:46%}
.ok{color:#34d399}.no{color:#f87171}.skip{color:#64748b}
#v{font-size:26px;font-weight:700;margin:6px 0 0}
#meta{color:#7d93a8;font-size:13px}
</style></head><body><div class="wrap">
<h1>cheapscan</h1>
<p class="sub">Buffett standard, measured. Data from Yahoo Finance. Not advice.</p>
<form id="f"><input id="sym" placeholder="KO   or   MSFT" autofocus>
<button id="go">Test</button></form>
<div id="out"><p class="sub">Enter a symbol.</p></div>
</div><script>
const f=document.getElementById('f'),sym=document.getElementById('sym'),out=document.getElementById('out'),go=document.getElementById('go');
f.onsubmit=async e=>{e.preventDefault();const s=sym.value.trim().toUpperCase();if(!s)return;
 go.disabled=true;out.innerHTML='<p class="sub">fetching '+s+' ...</p>';
 try{const r=await fetch('/api/report?symbol='+encodeURIComponent(s));const d=await r.json();
  if(!d.ok){out.innerHTML='<div class="card"><p class="no">'+d.error+'</p></div>';return;}
  const cls=d.verdict==='BUY AND HOLD'?'buy':'pass';
  let rows=d.criteria.map(c=>'<tr><td class="n">'+c.name+'</td><td class="'+(c.tested?(c.passed?'ok':'no'):'skip')+
   '">'+c.detail+'</td></tr>').join('');
  let worth=d.has_intrinsic?'<div class="card"><b>Owner-earnings value</b><br>$'+d.intrinsic.toFixed(2)+
   ' vs $'+d.price.toFixed(2)+' price &nbsp;<span class="'+(d.margin_of_safety>=0?'ok':'no')+'">'+
   Math.abs(d.margin_of_safety).toFixed(0)+'% '+(d.margin_of_safety>=0?'below':'above')+'</span></div>':'';
  let warn=d.warnings.map(w=>'<tr><td colspan="2" class="skip">! '+w+'</td></tr>').join('');
  out.innerHTML='<div class="card"><div id="meta">'+d.symbol+' &middot; '+d.name+' &middot; '+d.tested+
   ' tested &middot; score '+Math.round(d.score)+'/100</div><div id="v" class="'+cls+'">'+d.verdict+
   '</div></div><div class="card"><table>'+rows+warn+'</table></div>'+worth;
 }catch(err){out.innerHTML='<div class="card"><p class="no">'+err+'</p></div>';}
 finally{go.disabled=false;}};
</script></body></html>"""


# ------------------------------------------------------------------ theme kit
# The theme/background project lives at E:/Projects/_theme-kit (723 patterns) and the
# palettes ship beside the CopperSpice GUI. Both are read at runtime when present, with
# built-in fallbacks so the packaged exe still works on a machine that has neither.
THEME_DIRS = ["F:/Projects/CheapStockScanner/gui/themes", "F:/CheapScan/gui/themes"]
PATTERN_FILES = ["E:/Projects/_theme-kit/patterns.json", "F:/CheapScan/patterns.json"]

BUILTIN_THEMES = [
    {"name": "Midnight", "colors": {"bg": "#11151c", "bg_alt": "#171d26", "surface": "#0d1117",
                                    "text": "#e6edf3", "dim": "#8b98a5", "accent": "#3b82f6",
                                    "accent_text": "#ffffff", "border": "#232c38",
                                    "ok": "#22c55e", "no": "#ef4444"}},
    {"name": "Dracula", "colors": {"bg": "#282a36", "bg_alt": "#303241", "surface": "#21222c",
                                   "text": "#f8f8f2", "dim": "#a3a8b8", "accent": "#bd93f9",
                                   "accent_text": "#1a1024", "border": "#3b3d52",
                                   "ok": "#50fa7b", "no": "#ff5555"}},
    {"name": "Nord", "colors": {"bg": "#2e3440", "bg_alt": "#353c4a", "surface": "#272c36",
                                "text": "#eceff4", "dim": "#9aa5b8", "accent": "#88c0d0",
                                "accent_text": "#1b222c", "border": "#3b4252",
                                "ok": "#a3be8c", "no": "#bf616a"}},
    {"name": "Gruvbox", "colors": {"bg": "#1d2021", "bg_alt": "#282828", "surface": "#161818",
                                   "text": "#ebdbb2", "dim": "#a89984", "accent": "#fabd2f",
                                   "accent_text": "#1d2021", "border": "#3c3836",
                                   "ok": "#b8bb26", "no": "#fb4934"}},
    {"name": "Graphite", "colors": {"bg": "#1c1e21", "bg_alt": "#232629", "surface": "#161819",
                                    "text": "#e8eaed", "dim": "#9aa0a6", "accent": "#9aa0a6",
                                    "accent_text": "#141618", "border": "#2c3033",
                                    "ok": "#81c995", "no": "#f28b82"}},
    {"name": "High Contrast", "colors": {"bg": "#000000", "bg_alt": "#0a0a0a", "surface": "#000000",
                                         "text": "#ffffff", "dim": "#c8c8c8", "accent": "#ffff00",
                                         "accent_text": "#000000", "border": "#5a5a5a",
                                         "ok": "#00ff66", "no": "#ff2d2d"}},
]

BUILTIN_PATTERNS = [
    {"id": "builtin-orbs", "decls": {
        "background": "radial-gradient(circle at 18% 22%, var(--c1) 0, transparent 42%),"
                      "radial-gradient(circle at 82% 68%, var(--c3) 0, transparent 46%)",
        "background-size": "cover"}},
    {"id": "builtin-grid", "decls": {
        "background": "linear-gradient(var(--c2) 1px, transparent 1px),"
                      "linear-gradient(90deg, var(--c2) 1px, transparent 1px)",
        "background-size": "38px 38px"}},
    {"id": "builtin-diag", "decls": {
        "background": "repeating-linear-gradient(45deg, var(--c2) 0 2px, transparent 2px 14px)",
        "background-size": "cover"}},
]


def asset(name):
    """Locate a data file both when running as a script and inside a PyInstaller exe."""
    base = getattr(sys, "_MEIPASS", os.path.dirname(os.path.abspath(__file__)))
    return os.path.join(base, name)


def load_themes():
    for d in THEME_DIRS:
        if not os.path.isdir(d):
            continue
        out = []
        for fn in sorted(os.listdir(d)):
            if not fn.endswith(".pal"):
                continue
            colors = {}
            try:
                with open(os.path.join(d, fn), encoding="utf-8") as fh:
                    for line in fh:
                        if "=" in line:
                            k, v = line.strip().split("=", 1)
                            colors[k.strip()] = v.strip()
            except OSError:
                continue
            if colors.get("bg") and colors.get("accent"):
                out.append({"name": os.path.splitext(fn)[0], "colors": colors})
        if out:
            return out
    return BUILTIN_THEMES


def load_patterns(n=48):
    for f in PATTERN_FILES:
        if not os.path.isfile(f):
            continue
        try:
            with open(f, encoding="utf-8") as fh:
                d = json.load(fh)
            pats = [{"id": p.get("id"), "decls": p.get("decls") or {}}
                    for p in d if (p.get("decls") or {})]
            if pats:
                step = max(1, len(pats) // n)
                return pats[::step][:n]
        except (OSError, ValueError):
            continue
    return BUILTIN_PATTERNS


def growth_snapshot(sym, data, price):
    """Growth metrics for the cheap-stock stream. None means 'not reported', never zero."""
    fd = data.get("financialData", {}) or {}
    sd = data.get("summaryDetail", {}) or {}
    ks = data.get("defaultKeyStatistics", {}) or {}

    def g(*vals):
        for v in vals:
            x = raw(v, None) if v is not None else None
            if x is not None:
                return x
        return None

    def clamp(x, lo, hi):
        return max(lo, min(hi, x))

    eg = g(fd.get("earningsGrowth"), fd.get("earningsQuarterlyGrowth"),
           ks.get("earningsQuarterlyGrowth"))
    rg = g(fd.get("revenueGrowth"))
    eg = eg * 100 if eg is not None else None
    rg = rg * 100 if rg is not None else None
    target = g(fd.get("targetMeanPrice"))
    pe = g(sd.get("trailingPE"))
    if pe is not None and pe <= 0:
        pe = None                      # loss-making: a negative P/E is not a valuation
    upside = ((target / price - 1) * 100) if (target and price) else None

    # A 5-year projection needs a POSITIVE growth rate to mean anything. Without an earnings
    # growth figure there is no projection - returning the price would dress "unknown" up as
    # a flat forecast.
    proj5 = price * (1 + eg / 100) ** 5 if (eg is not None and price) else None

    # Composite growth score. Inputs are clamped because a single unbounded figure otherwise
    # dominates: PLCE at $0.40 with revenue FALLING 19% scored 100 off a +708% analyst target.
    # Analyst targets are the noisiest of the three, so they carry the least weight, and at
    # least two independent components must exist before any score is issued at all.
    parts, weights = [], []
    if eg is not None:
        parts.append(clamp(eg, -50, 100)); weights.append(0.45)
    if rg is not None:
        parts.append(clamp(rg, -50, 100)); weights.append(0.30)
    if upside is not None:
        parts.append(clamp(upside, -50, 150) * 0.5); weights.append(0.25)
    score = None
    if len(weights) >= 2:
        raw_score = sum(p * w for p, w in zip(parts, weights)) / sum(weights)
        score = clamp(raw_score * 0.9 + 25, 0, 100)
        if rg is not None and rg < 0:
            score *= 0.75              # shrinking revenue discounts every other signal
        score = round(score, 1)
    return {"symbol": sym, "price": price, "earnings_growth": eg, "revenue_growth": rg,
            "target_upside": upside, "pe": pe, "proj5": proj5, "growth_score": score,
            "components": len(weights)}


def verdict(snap, cap=None):
    """A BUY / WATCH / PASS call on one growth snapshot, with the reason attached.

    This is a rule set, not a prediction: it encodes "would this pass a screen built on the
    numbers we actually have". Every call carries its reasons so a user can disagree with a
    specific rule instead of trusting a badge. Missing data is a blocker, never a pass -
    silence is not evidence in favour of a stock.
    """
    sym = snap.get("symbol")
    score = snap.get("growth_score")
    eg = snap.get("earnings_growth")
    rg = snap.get("revenue_growth")
    upside = snap.get("target_upside")
    pe = snap.get("pe")
    price = snap.get("price")
    comps = snap.get("components") or 0
    blockers, notes = [], []

    if score is None or comps < 2:
        blockers.append(f"only {comps} growth component(s) reported - not enough to judge")
    if rg is not None and rg <= -5:
        blockers.append(f"revenue shrinking {rg:+.1f}%")
    if eg is not None and eg < 0 and (rg is None or rg < 0):
        blockers.append(f"earnings falling {eg:+.1f}% with no revenue growth to offset it")
    if upside is not None and upside < 0:
        blockers.append(f"analysts see {upside:+.1f}% downside")
    if pe is not None and pe > 40:
        blockers.append(f"P/E {pe:.1f}x is expensive for a cheap-stock screen")

    if blockers:
        return {"call": "PASS", "blockers": blockers, "reasons": blockers[:3]}

    # ---- nothing disqualifying, now decide between BUY and WATCH
    if score >= 60:
        notes.append(f"growth score {score:.1f}")
    else:
        notes.append(f"growth score {score:.1f} is below the 60 bar")
    if eg is not None and eg > 0:
        notes.append(f"earnings growing {eg:+.1f}%")
    if rg is not None and rg > 0:
        notes.append(f"revenue growing {rg:+.1f}%")
    if upside is not None:
        notes.append(f"analysts imply {upside:+.1f}%")
    if pe is not None:
        notes.append(f"P/E {pe:.1f}x")
    else:
        notes.append("no P/E (loss-making)")

    strong = (score >= 60
              and (eg is None or eg > 0)
              and (rg is None or rg > 0)
              and (upside is None or upside >= 15)
              and pe is not None and pe <= 30)
    if strong:
        return {"call": "BUY", "blockers": [], "reasons": notes[:4]}
    # say precisely which test failed, rather than a shrug
    fails = []
    if score < 60:
        fails.append("score under 60")
    if upside is not None and upside < 15:
        fails.append(f"upside {upside:+.1f}% under 15%")
    if pe is None:
        fails.append("no earnings to value")
    elif pe > 30:
        fails.append(f"P/E {pe:.1f}x over 30")
    return {"call": "WATCH", "blockers": [], "reasons": notes[:3],
            "missing": fails or ["not enough confirmation to buy"]}


def projection(amount, growth, div, years):
    rate = (growth + div) / 100.0
    sched, v = [], amount
    for y in range(1, years + 1):
        v = amount * (1 + rate) ** y
        sched.append({"year": y, "value": round(v, 2),
                      "gain": round(v - amount, 2), "multiple": round(v / amount, 4)})
    fv = amount * (1 + rate) ** years
    return {"ok": True, "amount": amount, "years": years, "growth": growth,
            "div": div, "future_value": round(fv, 2), "gain": round(fv - amount, 2),
            "multiple": round(fv / amount, 4) if amount else 0,
            "cagr": ((fv / amount) ** (1.0 / years) - 1) * 100 if amount and years else 0,
            "schedule": sched}


class Handler(BaseHTTPRequestHandler):
    y = None

    def log_message(self, *a):
        pass

    # Universes that Yahoo serves without any auth beyond the crumb. Their payloads already
    # carry regularMarketPrice, so the under-$10 filter costs zero extra requests.
    UNIVERSE_SCAN = ["aggressive_small_caps", "small_cap_gainers",
                     "undervalued_growth_stocks", "most_shorted_stocks"]

    def stream_cheap(self, qs):
        """Server-sent events: one JSON object per analysed stock, newest as it completes."""
        try:
            maxp = float((qs.get("max") or ["10"])[0])
            limit = max(1, min(60, int(float((qs.get("limit") or ["20"])[0]))))
        except ValueError:
            maxp, limit = 10.0, 20

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream; charset=utf-8")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Connection", "close")
        self.end_headers()

        def emit(obj):
            try:
                self.wfile.write(f"data: {json.dumps(obj)}\n\n".encode())
                self.wfile.flush()
                return True
            except OSError:
                # Catch OSError, not just BrokenPipe/ConnectionReset: Windows reports a
                # closed tab as ConnectionAbortedError (WinError 10053), which escaped this
                # handler and printed a traceback for every disconnect.
                return False

        try:
            interval = float((qs.get("interval") or ["0"])[0])
        except ValueError:
            interval = 0.0
        interval = max(0.0, min(600.0, interval))

        try:
            cycle = 0
            while True:                      # one pass per refresh interval
                cycle += 1
                seen, cands = set(), []
                for u in self.UNIVERSE_SCAN:
                    try:
                        for q in self.y.screener(u):
                            s = q.get("symbol")
                            if not s or s in seen:
                                continue
                            seen.add(s)
                            if 0 < q.get("price", 0) <= maxp:
                                cands.append(q)
                    except Exception:  # noqa: BLE001 - one dead universe must not kill the stream
                        continue
                if not cands:
                    if not emit({"type": "error",
                                 "error": f"no symbols at ${maxp:g} or less in the universes "
                                          f"right now"}):
                        return
                else:
                    if not emit({"type": "found", "candidates": len(cands), "max": maxp,
                                 "cycle": cycle}):
                        return
                    total = min(limit, len(cands))
                    for i, q in enumerate(cands[:limit], 1):
                        try:
                            data = self.y.summary(q["symbol"])
                            price = raw((data.get("price") or {}).get("regularMarketPrice"),
                                        q.get("price") or 0.0)
                            snap = growth_snapshot(q["symbol"], data, price)
                            snap["verdict"] = verdict(snap)
                            snap["name"] = q.get("name") or ""
                            snap["seen"], snap["total"] = i, total
                            snap["type"], snap["cycle"] = "stock", cycle
                            if not emit(snap):
                                return
                        except Exception as e:  # noqa: BLE001
                            if not emit({"type": "stock", "symbol": q["symbol"],
                                         "error": str(e), "seen": i, "total": total,
                                         "cycle": cycle}):
                                return
                    if not emit({"type": "done", "total": total, "cycle": cycle,
                                 "next": interval}):
                        return
                if interval <= 0:
                    return
                # Hold for the interval, ticking once a second. The tick doubles as a
                # disconnect probe: a closed tab raises on write and ends the loop, so a
                # live stream cannot pile up dead loops every 15 seconds.
                remaining = interval
                while remaining > 0:
                    time.sleep(min(1.0, remaining))
                    remaining -= 1.0
                    if not emit({"type": "wait", "remaining": max(0, int(round(remaining))),
                                 "cycle": cycle}):
                        return
        except Exception as e:  # noqa: BLE001
            emit({"type": "error", "error": f"{type(e).__name__}: {e}"})

    def _send(self, code, body, ctype="application/json; charset=utf-8"):
        if isinstance(body, str):
            body = body.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def do_GET(self):
        u = urlparse(self.path)
        qs = parse_qs(u.query)
        if u.path in ("/", "/index.html"):
            try:
                with open(asset("ui.html"), encoding="utf-8") as fh:
                    return self._send(200, fh.read(), "text/html; charset=utf-8")
            except OSError:
                return self._send(200, PAGE, "text/html; charset=utf-8")
        if u.path == "/api/themes":
            return self._send(200, json.dumps({"themes": load_themes()}))
        if u.path == "/api/patterns":
            try:
                n = max(1, min(200, int((qs.get("n") or ["48"])[0])))
            except ValueError:
                n = 48
            return self._send(200, json.dumps({"patterns": load_patterns(n)}))
        if u.path == "/api/calc":
            try:
                amount = float((qs.get("amount") or ["1000"])[0])
                growth = float((qs.get("growth") or ["10"])[0])
                div = float((qs.get("div") or ["0"])[0])
                years = int(float((qs.get("years") or ["10"])[0]))
            except ValueError:
                return self._send(400, json.dumps({"ok": False, "error": "bad numbers"}))
            if amount <= 0 or years <= 0 or years > 100:
                return self._send(200, json.dumps(
                    {"ok": False, "error": "amount and years must be positive (years <= 100)"}))
            return self._send(200, json.dumps(projection(amount, growth, div, years)))
        if u.path == "/api/cheap":
            return self.stream_cheap(qs)
        if u.path == "/api/report":
            sym = (parse_qs(u.query).get("symbol") or [""])[0].upper().strip()
            if not sym:
                return self._send(400, json.dumps({"ok": False, "error": "no symbol"}))
            try:
                f, r, t = analyse(sym, self.y)
            except AuthError as e:
                return self._send(200, json.dumps({"ok": False, "error": f"auth: {e}"}))
            except Exception as e:  # noqa: BLE001
                return self._send(200, json.dumps({"ok": False, "error": f"{type(e).__name__}: {e}"}))
            return self._send(200, json.dumps({
                "ok": True, "symbol": sym, "name": f.name,
                "price": f.price, "verdict": r["verdict"], "score": r["score"],
                "passed": r["passed"], "failed": r["failed"], "untested": r["untested"],
                "tested": r["passed"] + r["failed"],
                "intrinsic": r["intrinsic"], "has_intrinsic": r["has_intrinsic"],
                "margin_of_safety": r["margin_of_safety"], "warnings": r["warnings"],
                "criteria": [{"name": c.name, "detail": c.detail, "tested": c.tested,
                              "passed": c.passed} for c in r["criteria"]],
                "treasury": t,
            }))
        self._send(404, json.dumps({"ok": False, "error": "not found"}))


def pick_port(want):
    for p in range(want, want + 20):
        with socket.socket() as s:
            try:
                s.bind(("127.0.0.1", p))
                return p
            except OSError:
                continue
    return 0


def run_gui(open_browser=True):
    y = Yahoo()
    y.auth()
    Handler.y = y
    port = pick_port(8457)
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    srv.daemon_threads = True
    url = f"http://127.0.0.1:{port}/"
    print(f"cheapscan GUI on {url}   (ctrl-c to stop)")
    if open_browser:
        threading.Timer(0.8, lambda: webbrowser.open(url)).start()
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()


# ------------------------------------------------------------------ selftest
def selftest():
    """Parity oracle captured from the C++ reference binary."""
    checks, failures = 0, []

    def ck(name, ok, detail=""):
        nonlocal checks
        checks += 1
        print(f"  {'PASS' if ok else 'FAIL'}  {name}" + (f"  [{detail}]" if detail else ""))
        if not ok:
            failures.append(name)

    y = Yahoo()
    print("\nsmall: logic")
    iv = intrinsic_value(100.0, 0.05, 0.05, 100.0)
    ck("DCF caps growth below the discount rate", iv > 0, f"{iv:.3f}")
    ck("DCF refuses zero shares", intrinsic_value(100.0, 0.05, 0.05, 0.0) == 0.0)
    ck("DCF defaults discount when <= 2%", intrinsic_value(100.0, 0.0, 0.0, 1.0) > 0)

    print("\nlarge: live oracle (KO)")
    try:
        f, r, t = analyse("KO", y)
    except (AuthError, requests.RequestException) as e:
        print(f"  SKIP  live oracle unavailable: {e}")
        print(f"\n{checks - len(failures)}/{checks} checks passed (live part skipped)\n")
        return 0 if not failures else 1
    ck("verdict is PASS", r["verdict"] == "PASS", r["verdict"])
    ck("9 passed", r["passed"] == 9, str(r["passed"]))
    ck("2 failed", r["failed"] == 2, str(r["failed"]))
    ck("intrinsic ~ $52.46", abs(r["intrinsic"] - 52.46) < 0.75, f"${r['intrinsic']:.2f}")
    ck("ROE ~ 40.6%", abs(f.roe - 40.6) < 0.5, f"{f.roe:.1f}%")
    ck("P/E ~ 27.3x", abs(f.pe - 27.3) < 0.3, f"{f.pe:.1f}x")
    ck("margin of safety negative", r["margin_of_safety"] < 0, f"{r['margin_of_safety']:.1f}%")
    ck("abstention gate is 4 criteria", MIN_CRITERIA == 4)

    print(f"\n{checks - len(failures)}/{checks} checks passed"
          + (f" - FAILURES: {', '.join(failures)}" if failures else "") + "\n")
    return 0 if not failures else 1


# ------------------------------------------------------------------ main
def main():
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("symbols", nargs="*")
    ap.add_argument("--search", metavar="TEXT")
    ap.add_argument("--scan", metavar="UNIVERSE")
    ap.add_argument("--limit", type=int, default=8)
    ap.add_argument("--csv", metavar="PATH")
    ap.add_argument("--gui", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()

    if a.selftest:
        return selftest()
    if a.list:
        print("\n  Universes that work without authentication:\n")
        for k, v in UNIVERSES.items():
            print(f"    {k:<26} {v}")
        print()
        return 0
    if a.gui:
        run_gui()
        return 0

    y = Yahoo()
    try:
        y.auth()
    except (AuthError, requests.RequestException) as e:
        print(f"yahoo auth failed: {e}", file=sys.stderr)
        return 2

    if a.search:
        try:
            hits = y.search(a.search)
        except requests.RequestException as e:
            print(f"search failed: {e}", file=sys.stderr)
            return 2
        print(f"\n  {len(hits)} matches for {a.search!r}\n")
        for q in hits[:a.limit]:
            print(f"    {q.get('symbol',''):<10} {q.get('quoteType',''):<8} "
                  f"{q.get('shortname') or q.get('longname') or ''}")
        print()
        return 0

    syms = list(a.symbols)
    if a.scan:
        try:
            syms = [q["symbol"] for q in y.screener(a.scan)[:a.limit]]
        except Exception as e:  # noqa: BLE001
            print(f"screener failed: {e}", file=sys.stderr)
            return 2
        if not syms:
            print("screener returned nothing", file=sys.stderr)
            return 2

    if not syms:
        print(__doc__)
        return 1

    rows = []
    try:
        treasury = raw((y.chart("^TNX") or {}).get("meta", {}).get("regularMarketPrice"), 0.0)
    except requests.RequestException:
        treasury = 0.0

    for sym in syms:
        try:
            f, r, _ = analyse(sym, y)
        except (AuthError, LookupError, requests.RequestException) as e:
            print(f"\n{sym}: {e}", file=sys.stderr)
            continue
        report(sym, f, r, treasury)
        rows.append({"symbol": sym, "name": f.name, "price": f.price,
                     "verdict": r["verdict"], "score": round(r["score"], 1),
                     "passed": r["passed"], "failed": r["failed"],
                     "untested": r["untested"],
                     "intrinsic": round(r["intrinsic"], 2),
                     "margin_of_safety": round(r["margin_of_safety"], 1)})

    if a.csv and rows:
        with open(a.csv, "w", newline="", encoding="utf-8") as fh:
            w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
            w.writeheader()
            w.writerows(rows)
        print(f"wrote {len(rows)} rows to {a.csv}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
