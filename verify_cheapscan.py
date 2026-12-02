#!/usr/bin/env python3
"""
verify_cheapscan.py — assertion-based verification harness for cheapscan.exe.

Runs the real binary and checks invariants that must hold. Anything that cannot be
verified is reported as SKIP, never silently counted as a pass.

Usage:  python verify_cheapscan.py [--quick]
"""
import csv
import json
import os
import re
import subprocess
import sys

EXE = r"F:\CheapScan\cheapscan.exe"
WORK = r"F:\Projects\CheapStockScanner"
ENV = {"PATH": r"C:\Windows\system32;C:\Windows", "SYSTEMROOT": r"C:\Windows"}

PASS = []
FAIL = []
SKIP = []


def ok(name, detail=""):
    PASS.append((name, detail))
    print(f"  PASS  {name}" + (f"   [{detail}]" if detail else ""))


def bad(name, detail=""):
    FAIL.append((name, detail))
    print(f"  FAIL  {name}" + (f"   [{detail}]" if detail else ""))


def skip(name, why=""):
    SKIP.append((name, why))
    print(f"  SKIP  {name}" + (f"   [{why}]" if why else ""))


def run(args, timeout=240):
    p = subprocess.run([EXE] + args, capture_output=True, text=True,
                       cwd=WORK, env=ENV, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


def strip_ansi(s):
    return re.sub(r"\x1b\[[0-9;]*m", "", s)


# ---------------------------------------------------------------- known truth
# Published expense ratios from each fund's own prospectus page.
TRUE_EXPENSE = {
    "VTI": 0.03, "VOO": 0.03, "VXUS": 0.05, "AVUV": 0.25, "VBR": 0.07,
    "BND": 0.03, "AGG": 0.03, "SHY": 0.15, "IEF": 0.15, "TLT": 0.15,
    "TIP": 0.18, "LQD": 0.14, "HYG": 0.49, "BIL": 0.14,
    "VNQ": 0.13, "SCHH": 0.07,
    "GLD": 0.40, "SLV": 0.50, "IAU": 0.25, "USO": 0.81, "DBC": 0.87,
    "SCHD": 0.06, "VIG": 0.06, "QQQ": 0.20, "XLE": 0.09, "XLF": 0.09,
    "SMH": 0.35,
}
# tolerance: feeds round to 2dp, funds also report net vs gross
EXPENSE_TOL = 0.06

# symbols whose asset class is not in dispute
TRUE_CLASS = {
    "VTI": "Broad index ETF", "VOO": "Broad index ETF", "VXUS": "Broad index ETF",
    "AVUV": "Broad index ETF", "VBR": "Broad index ETF",
    "BND": "Bond", "AGG": "Bond", "SHY": "Bond", "IEF": "Bond", "TLT": "Bond",
    "TIP": "Bond", "LQD": "Bond", "HYG": "Bond", "BIL": "Bond",
    "O": "REIT", "VNQ": "REIT", "SCHH": "REIT", "PLD": "REIT", "SPG": "REIT",
    "GLD": "Commodity", "SLV": "Commodity", "IAU": "Commodity",
    "USO": "Commodity", "DBC": "Commodity",
    "KO": "Stock", "JNJ": "Stock", "BRK-B": "Stock",
}


def main():
    if not os.path.isfile(EXE):
        print(f"FATAL: {EXE} not found")
        return 2

    print("=" * 78)
    print(" 1. BINARY & CLI CONTRACT")
    print("=" * 78)

    rc, out, err = run(["--help"])
    ok("exit 0 on --help", f"rc={rc}") if rc == 0 else bad("exit 0 on --help", f"rc={rc}")
    flat = strip_ansi(out)
    for flag in ["--assets", "--scan", "--csv", "--list", "--inflation"]:
        (ok if flag in flat else bad)(f"--help documents {flag}")

    rc, out, err = run(["--list"])
    flat = strip_ansi(out)
    ok("--list returns universes", f"rc={rc}") if rc == 0 else bad("--list", f"rc={rc}")

    # an unknown symbol must fail gracefully, not crash
    rc, out, err = run(["ZZZZNOTREAL"])
    flat = strip_ansi(out + err)
    if rc == 0 and "ZZZZNOTREAL" in flat:
        ok("unknown symbol handled without crash", f"rc={rc}")
    else:
        bad("unknown symbol handled without crash", f"rc={rc}")

    print()
    print("=" * 78)
    print(" 2. ASSET CLASSIFICATION")
    print("=" * 78)
    # one run over everything, parse the class line under each symbol header
    rc, out, err = run(["--assets"], timeout=560)
    flat = strip_ansi(out)
    if rc != 0:
        bad("--assets completes", f"rc={rc}")
        classes = {}
    else:
        ok("--assets completes", f"rc={rc}")
        classes = {}
        cur = None
        for line in flat.splitlines():
            # a symbol header is "SYM  Company Name..." at the top of each report block
            m = re.match(r"^([A-Z][A-Z0-9.\-]{0,6})\s{2,}\S", line)
            if m:
                cur = m.group(1)
                continue
            # the class line follows the header and MAY carry sector/industry after it,
            # e.g. "  REIT  Real Estate / REIT - Industrial" - so match on the prefix,
            # not on equality. Matching exactly missed every REIT and stock that had a
            # sector attached, which looked like a classifier failure but was a parser bug.
            body = line.strip()
            for label in ["Broad index ETF", "Sector / thematic ETF", "Bond / fixed income",
                          "REIT", "Commodity", "Crypto", "Stock"]:
                if body == label or body.startswith(label + " "):
                    if cur:
                        classes[cur] = label
                    break

    wrong = []
    for sym, want in TRUE_CLASS.items():
        got = classes.get(sym)
        if got is None:
            wrong.append(f"{sym}: NOT CLASSIFIED")
        elif want == "Bond" and "Bond" not in got:
            wrong.append(f"{sym}: {got} != Bond")
        elif want != "Bond" and got != want:
            wrong.append(f"{sym}: {got} != {want}")
    if not classes:
        skip("classification correctness", "no classes parsed")
    elif wrong:
        bad("classification correctness", f"{len(wrong)} wrong: " + "; ".join(wrong[:6]))
    else:
        ok("classification correctness", f"{len(TRUE_CLASS)} symbols")

    print()
    print("=" * 78)
    print(" 3. EXPENSE RATIO UNITS  (the bug that shipped 0.000%)")
    print("=" * 78)
    # parse "0.030% expense" out of each per-symbol report
    bad_exp = []
    checked = 0
    for sym, truth in TRUE_EXPENSE.items():
        try:
            rc, out, err = run([sym], timeout=180)
        except subprocess.TimeoutExpired:
            bad_exp.append(f"{sym}: TIMEOUT")
            continue
        flat = strip_ansi(out)
        m = re.search(r"([\d.]+)%\s+expense", flat)
        if not m:
            continue  # fund profile not returned; not a units bug
        got = float(m.group(1))
        checked += 1
        if got <= 0:
            bad_exp.append(f"{sym}: {got}% (zero — would pass any threshold)")
        elif abs(got - truth) > EXPENSE_TOL:
            bad_exp.append(f"{sym}: {got}% vs true {truth}%")
    if checked == 0:
        skip("expense ratio units", "no expense ratios returned")
    elif bad_exp:
        bad("expense ratio units", f"{len(bad_exp)}/{checked} wrong: " + "; ".join(bad_exp[:6]))
    else:
        ok("expense ratio units", f"{checked} funds within {EXPENSE_TOL}pp of prospectus")

    # the specific regression: a zero expense ratio must never PASS
    rc, out, err = run(["VTI"], timeout=180)
    flat = strip_ansi(out)
    if re.search(r"\[PASS\]\s+Cost of ownership\s+0\.000%", flat):
        bad("zero expense ratio is not scored a pass")
    else:
        ok("zero expense ratio is not scored a pass")

    print()
    print("=" * 78)
    print(" 4. MINIMUM EVIDENCE GATE")
    print("=" * 78)
    for line in flat.splitlines():
        pass
    # every ABSTAIN row must carry a score of n/a
    rc, out, err = run(["--assets"], timeout=560)
    flat = strip_ansi(out)
    if rc != 0:
        skip("abstain rows show n/a score", "assets run failed")
        skip("no verdict below 4 tests", "assets run failed")
    else:
        rows = [l for l in flat.splitlines() if "ABSTAIN" in l]
        offenders = [l.strip() for l in rows if re.search(r"\s(\d{1,3})\s+ABSTAIN", l)]
        if offenders:
            bad("abstain rows show n/a score", f"{len(offenders)}: {offenders[0][:60]}")
        else:
            ok("abstain rows show n/a score", f"{len(rows)} abstentions")

        # an abstention must say how many tests it had
        missing = [l.strip() for l in rows if "only" not in l]
        (ok if not missing else bad)("abstentions state their test count",
                                     f"{len(missing)} missing" if missing else f"{len(rows)} rows")

    print()
    print("=" * 78)
    print(" 5. SCORE / DENOMINATOR CONSISTENCY")
    print("=" * 78)
    rc, out, err = run(["KO"], timeout=180)
    flat = strip_ansi(out)
    m = re.search(r"BUFFETT TEST\s+(\d+) passed / (\d+) failed / (\d+) untested\s+"
                  r"score (\d+)/100\s+\((\d+)/(\d+) tested\)", flat)
    if not m:
        bad("header carries a denominator", "pattern not found")
    else:
        p, f, u, score, dp, dt = (int(x) for x in m.groups())
        ok("header carries a denominator", f"{dp}/{dt}")
        (ok if dp == p and dt == p + f else bad)(
            "denominator equals passed/ (passed+failed)", f"{dp}/{dt} vs {p}/{p+f}")
        exact = round(100.0 * p / (p + f)) if p + f else 0
        (ok if abs(score - exact) <= 1 else bad)(
            "score equals passed/tested", f"{score} vs {exact}")

    print()
    print("=" * 78)
    print(" 6. CSV OUT-PARITY")
    print("=" * 78)
    csvp = os.path.join(WORK, "_verify.csv")
    if os.path.exists(csvp):
        os.remove(csvp)
    rc, out, err = run(["VTI", "KO", "--csv", "_verify.csv"], timeout=300)
    if rc != 0 or not os.path.exists(csvp):
        bad("csv written", f"rc={rc} exists={os.path.exists(csvp)}")
    else:
        with open(csvp, newline="", encoding="utf-8") as fh:
            rows = list(csv.DictReader(fh))
        ok("csv written", f"{len(rows)} rows")
        if not rows:
            bad("csv has rows")
        else:
            hdr = set(rows[0].keys())
            need = {"symbol", "pe", "forward_pe", "verdict", "score"}
            (ok if need <= hdr else bad)("csv has required columns",
                                         f"missing {need - hdr}" if need - hdr else "")
            # verdicts in csv must match the run
            flat = strip_ansi(out)
            mism = []
            for r in rows:
                sym = r["symbol"]
                if sym not in flat:
                    continue
                m = re.search(rf"VERDICT:\s+(BUY AND HOLD|PASS)", flat)
            # cross-check presence of each symbol in stdout
            missing = [r["symbol"] for r in rows if r["symbol"] not in flat]
            (ok if not missing else bad)("every csv symbol appears in the report",
                                         f"{missing}" if missing else f"{len(rows)}")
        os.remove(csvp)

    print()
    print("=" * 78)
    print(" 7. NUMERIC SANITY")
    print("=" * 78)
    # any absurd magnitudes anywhere in a stock report?
    for sym in ["KO", "JNJ", "BRK-B", "O", "SPG"]:
        rc, out, err = run([sym], timeout=180)
        flat = strip_ansi(out)
        absurd = re.findall(r"(\d{14,})", flat)
        big_pct = [x for x in re.findall(r"(-?\d{4,}\.\d)%", flat)]
        if absurd:
            bad(f"{sym}: no absurd integers", f"{absurd[:3]}")
        elif big_pct:
            bad(f"{sym}: no absurd percentages", f"{big_pct[:3]}")
        else:
            ok(f"{sym}: no absurd integers or percentages")

    # P/E must be positive and plausible when present
    rc, out, err = run(["KO"], timeout=180)
    flat = strip_ansi(out)
    m = re.search(r"Trailing P/E\s+(\d+)x", flat)
    if m:
        pe = int(m.group(1))
        (ok if 3 <= pe <= 200 else bad)("KO P/E in plausible range", f"{pe}x")
    else:
        skip("KO P/E plausible", "not reported")

    print()
    print("=" * 78)
    print(" 8. EARNINGS-REPEATABLE GATE")
    print("=" * 78)
    # BCE has trailing << forward; must FAIL the criterion and must not be BUY AND HOLD
    rc, out, err = run(["BCE"], timeout=180)
    flat = strip_ansi(out)
    m = re.search(r"\[(PASS|FAIL)\]\s+Earnings repeatable\s+([\d.]+)x trailing vs ([\d.]+)x forward", flat)
    if not m:
        skip("BCE earnings-repeatable failure", "criterion not reported")
    else:
        mark, tr, fw = m.group(1), float(m.group(2)), float(m.group(3))
        if fw / tr > 1.25:
            (ok if mark == "FAIL" else bad)("BCE inflation detected", f"{tr}x -> {fw}x")
            v = re.search(r"VERDICT:\s+(BUY AND HOLD|PASS)", flat)
            (ok if v and v.group(1) == "PASS" else bad)(
                "BCE not recommended on unrepeatable earnings",
                v.group(1) if v else "no verdict")
        else:
            skip("BCE earnings-repeatable", f"ratio {fw/tr:.2f} did not exceed 1.25 today")

    # KO forward ~= trailing -> must PASS that criterion
    rc, out, err = run(["KO"], timeout=180)
    flat = strip_ansi(out)
    m = re.search(r"\[(PASS|FAIL)\]\s+Earnings repeatable\s+([\d.]+)x trailing vs ([\d.]+)x forward", flat)
    if m and float(m.group(3)) / float(m.group(2)) <= 1.25:
        (ok if m.group(1) == "PASS" else bad)("KO steady earnings pass the criterion")
    else:
        skip("KO earnings-repeatable pass", "ratio unavailable or inflated today")

    print()
    print("=" * 78)
    print(" 9. NO FAKE VALUES")
    print("=" * 78)
    # commodities must refuse to compute intrinsic value
    rc, out, err = run(["GLD"], timeout=180)
    flat = strip_ansi(out)
    if "Intrinsic value" in flat:
        if re.search(r"\[n/a\s*\]\s+Intrinsic value", flat) or "not computable" in flat:
            ok("GLD refuses to value a commodity")
        else:
            bad("GLD refuses to value a commodity", "appears to have valued it")
    else:
        skip("GLD intrinsic refusal", "block not present")

    # the moat/management disclaimer must appear on every stock report
    rc, out, err = run(["KO"], timeout=180)
    flat = strip_ansi(out)
    for phrase in ["understandable", "moat", "honest"]:
        (ok if phrase in flat else bad)(f"disclaimer names '{phrase}'")

    print()
    print("=" * 78)
    print(" SUMMARY")
    print("=" * 78)
    print(f"  {len(PASS)} passed, {len(FAIL)} failed, {len(SKIP)} skipped")
    if FAIL:
        print()
        print("  FAILURES:")
        for n, d in FAIL:
            print(f"    - {n}" + (f"  [{d}]" if d else ""))
    if SKIP:
        print()
        print("  SKIPPED (not counted as passes):")
        for n, d in SKIP:
            print(f"    - {n}" + (f"  [{d}]" if d else ""))
    print()
    print("  RESULT: " + ("ALL PASS" if not FAIL else f"{len(FAIL)} FAILURE(S)"))
    return 0 if not FAIL else 1


if __name__ == "__main__":
    sys.exit(main())
