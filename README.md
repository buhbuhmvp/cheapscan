# cheapscan

Find cheap stocks **and** inexpensive assets, test each against a reconstructed Buffett
standard, and print a plain verdict: **BUY AND HOLD** or **PASS**.

Written in C++17, single file, ~2,000 lines. Ships as a self-contained `cheapscan.exe`.

```
cheapscan.exe KO                    full report on one symbol
cheapscan.exe --search "vanguard bond"     find any stock, ETF, index fund, bond or REIT
cheapscan.exe --search "vanguard" --class bond    the same search, one asset class only
cheapscan.exe --assets              scan a mixed universe across every asset class
cheapscan.exe --chart --amount 10000 --years 10   draw the growth chart
cheapscan.exe --scan undervalued_large_caps --limit 8
cheapscan.exe --csv out.csv         write every row to CSV
cheapscan.exe --list                the working Yahoo universes
cheapscan.exe --inflation 3.0       assumed inflation for the real-yield test
```

---

## Search

`--search` looks a **name** up instead of making you guess a ticker, and returns the asset type
for every hit so you know what you are about to analyse:

```
SEARCH  "vanguard bond"   7 of 7 hits shown
--------------------------------------------------------------------------
SYMBOL    TYPE      EXCHANGE            NAME
VBTIX     MUTUALFUND NASDAQ             Vanguard Bond Index Fund Total
VBMFX     MUTUALFUND NASDAQ             Vanguard Bond Index Fund Total
BSV.MX    ETF       Mexico             VANGUARD BOND INDEX FUNDS SHORT
BND.MX    ETF       Mexico             VANGUARD BOND INDEX FUNDS TOTAL
```

`--class stock|etf|index|bond|reit|commodity` narrows the list. When a filter matches nothing the
tool says **what the search actually returned** rather than leaving a dead end — searching
"vanguard" alone returns equity ETFs only, so `--class bond` on it correctly finds nothing and
says so:

```
no "bond" results in those hits.
this search returned: ETF x7
try a more specific query, e.g. --search "vanguard bond"
```

---

## Growth chart

`--chart` draws a filled area chart plus a year-by-year table. The inflation-adjusted series is
drawn as the top edge **inside** the fill, so the erosion from inflation is visible as a gap
rather than asserted in prose:

```
GROWTH CHART   10.0k at 14.9%/yr for 10 years
--------------------------------------------------------------------------
40.1k      |                                                 ###
35.4k      |                                            ########
30.8k      |                                       ##########===
26.2k      |                                  ##########=====###
21.6k      |                             #####=====#############
16.9k      |                  #####======#######################
12.3k      |   #####=====#######################################
10.0k      |========############################################
           +----------------------------------------------------
           now                      5y                      10y
```

The first attempt drew a **line** chart, which in a fixed character grid rendered as scattered
`#` marks and stray dots — unreadable at any size. Filling from the baseline up makes the shape
unmistakable.

A chart is **refused** when there is no growth rate to project. A commodity or bond fund has no
earnings to compound, and drawing a line anyway would be inventing data:

```
no growth chart: this asset has no earnings growth rate to project,
so a line would be invented rather than computed
```

---

## Why every asset class gets different criteria

"Cheap and undervalued" means something different for every asset, and one score across
classes would be a lie dressed as a number. A gold ETF has no return on equity. A Treasury has
no moat. A REIT's earnings are distorted by depreciation, which is why the industry uses FFO.

So the class is **detected from the feed** — never assumed — and each one gets its own test:

| Class | What is actually measured |
|---|---|
| **Stock** | ROE ≥ 15%, debt ≤ 5× earnings, margin ≥ 10%, positive owner earnings, 25% margin of safety, P/E < 25 |
| **Broad index ETF** | Expense ratio ≤ 0.20%, fund size ≥ $1B, distribution. On a wide index fund cost is the only thing you control |
| **Sector / thematic ETF** | Expense ≤ 0.50%, aggregate P/E < 25, plus a concentration warning |
| **REIT** | Yield ≥ 3%, payout ≤ 90%, P/E < 20 (proxy), debt/equity ≤ 150% |
| **Bond fund** | **Real yield vs inflation** — the only test that matters for fixed income — plus expense ≤ 0.30% |
| **Commodity** | Position within its 52-week range only. **No intrinsic value is computed** |
| **Crypto** | Out of scope, and says so rather than inventing a number |

Measured examples:

```
TLT   Bond / fixed income    Real yield, expense 0.150%          -> PASS
GLD   Commodity              Range position 12%, intrinsic n/a   -> PASS (cannot value it)
O     REIT                   Yield, payout, P/E proxy, leverage  -> tested as a REIT
```

---

## The Buffett test, and its limits

Every criterion is printed with the value, the threshold, and **why it matters**. Nothing is a
black box — you can disagree with a specific line rather than with a verdict.

```
BUFFETT TEST   8 passed / 2 failed / 0 untested   score 80/100
  [PASS] Return on equity        42.1% (needs >= 15%)
  [PASS] Debt vs earnings        3.1 years of earnings to clear total debt
  [PASS] Free cash flow          5.22B (needs > 0)
  [FAIL] Margin of safety        $62.55 intrinsic vs $92.81 price (48% above)
  [FAIL] Trailing P/E            28x (needs < 25x)
```

**Intrinsic value** is owner earnings capitalised at the 10-year Treasury, then demanding 25%
off — Buffett's own method, using the risk-free rate with no added risk premium and letting
certainty be the margin of safety.

**What a screen cannot do, and the report says so every run:** whether the business is
understandable, whether the moat is durable, whether management is honest. Those are the
questions Buffett actually spends his time on.

---

## Three data sources, and what each is honestly worth

| Source | Used for | Note |
|---|---|---|
| **Yahoo Finance** | Primary quote, fundamentals, screener universes | Needs a browser User-Agent; an `Accept:` header breaks it with HTTP 406 |
| **CNBC** | Independent quote + fundamentals cross-check | Returns **403 without a browser UA**. A disagreement >1% in price or >10% in P/E is printed as a warning |
| **Fox Business** | Company identity + day direction | **No JSON quote API exists.** The page is 430 KB of HTML with no embedded price and no `/api` path; every `api.foxbusiness.com` guess returns the same landing page. Used for corroboration only, and labelled as such |

The tool reports the price difference between Yahoo and CNBC on every run, because a
disagreement between two feeds is itself a finding.

---

## Bugs found by running it, not by reading it

**An expense ratio that printed as 0.000% and scored a PASS.** VTI returned
`[PASS] Cost of ownership  0.000% expense ratio (needs <= 0.20%)` followed by
`1 passed / 0 failed — score 100/100 — VERDICT: BUY AND HOLD`.

VTI's real expense ratio is **0.03%**. Yahoo returns `annualReportExpenseRatio` as a *fraction*
(`0.0003`), and the unit-conversion guard was `if (er < 1.0 && er > 0.0005) er *= 100.0`. VTI's
`0.0003` sat **below the threshold**, so it was never converted — stored as 0.0003, rendered
`%.3f` as `0.000`, and compared against `<= 0.20`, which it trivially passed. TLT's `0.0015`
cleared the guard and became 0.15%, which is why one fund looked right and another did not.

The fix reads Yahoo's own `fmt` string (`"0.03%"`) instead of inferring units from magnitude,
falling back to ×100. This is the worst class of bug in a screener — **missing data silently
scored as a pass**, producing a confident recommendation from a number that did not exist.

**One test produced a verdict.** With the expense ratio broken, VTI had exactly one evaluable
criterion and still returned BUY AND HOLD at 100/100. Added a **minimum evidence gate**: below
four evaluated criteria the tool returns **ABSTAIN** — *"there is not enough data here for a
recommendation either way — this is an abstention, not a rejection."* The gate had to be applied
in the class dispatcher as well as the stock path, because the fund/bond/REIT/commodity branches
built their results directly and bypassed it entirely.

**A score with no denominator.** `100/100` from one test and `100/100` from ten read identically.
The header now carries `(1/1 tested)` and the table shows `n/a` while abstaining.

**A "cheap" stock with inflated trailing earnings.** This one came from reading a scan result
rather than from an error message. Five large caps screened at single-digit P/Es, which looks
like a bargain — and CNBC independently confirmed every figure (ALL 4.97, CHTR 2.85, BCE 4.22,
NLY 4.56, FIS 5.60). The data was right. The **interpretation** was wrong.

The tell is the *forward* P/E:

| Symbol | Trailing | Forward | Meaning |
|---|---|---|---|
| BCE | 4.22 | **11.45** | earnings expected to fall ~63% |
| ALL | 4.97 | **8.50** | earnings expected to fall ~42% |
| NLY | 4.56 | 5.84 | earnings expected to fall |

When the forward P/E sits well above the trailing one, the trailing figure was inflated by
something non-recurring — an asset sale, a tax benefit, an insurance reserve release — and will
not repeat. The stock is not as cheap as it looks.

Before the fix, **Allstate scored 90/100 and returned BUY AND HOLD** on earnings that its own
forward estimate says will drop 42%. It now fails a criterion called **"Earnings repeatable"**
and is gated to PASS. This is the single most valuable check in the tool, because it is exactly
the trap a P/E screen is built to fall into.

```
[FAIL] Earnings repeatable   5.0x trailing vs 8.9x forward (forward is 78% higher)
! Blocked on earnings quality, not price. The trailing earnings look inflated by a
  one-off, so the cheapness is an accounting artefact rather than a bargain.
```

**Reading EBITDA into `earnings_growth`.** A copy-paste error destroyed the real growth figure
and printed "Earnings growth 16997999616.0%" — which then fed a ten-year projection and produced
"$1 becomes $1e79".

**Compounding an unclamped growth rate.** Even after the fix, a growth rate measured off a
depressed base year (61%) was compounded for a decade, giving an absurd "62.95% expected return".
The projection input is now clamped to ±25% and **says when it clamped**:

```
Earnings growth    61.2%  (clamped to 25.0% for the projection: 61.2% is a
                           low-base-year artefact, not a decade-long rate)
Expected return    26.75% per year
```

**REITs that never say "REIT".** Detection keyed on the word `reit` missed *Realty Income
Corporation* and *Simon Property* entirely — they were scored as stocks and failed on ROE.
Fixed by also matching `realty`, `properties`, `property trust` and `storage`.

**Every ETF rejected as "no fundamentals".** The validity check required P/E, P/B or ROE. A fund
has none of those **by design**, so TLT and GLD were silently dropped. Fixed by accepting an
expense ratio, yield or market cap as proof the fetch worked.

**Crumbs expiring mid-scan.** Symbols late in a long run silently lost their fundamentals,
which reads as "no data" rather than "rate-limited". Now drops the crumb, re-handshakes and
retries once.

---

## Known weakness: the fund criteria are too thin to earn a verdict

Roughly two-thirds of the asset universe now returns **ABSTAIN** rather than a verdict, and
that is the correct answer given the data:

```
VTI   24x   -   -   -   -   n/a   ABSTAIN  (only 1 test)
BND    -    -   -   -   -   n/a   ABSTAIN  (only 1 test)
GLD    -    -   -   -   -   n/a   ABSTAIN  (only 1 test)
KO    28x  42% 29% 5.22B 14.9%  82   PASS
O     41x   3% 21% 1.58B 23.0%  75   PASS
```

A broad index fund only yields **one** evaluable criterion — its expense ratio — because the
fund-size and distribution tests need `totalAssets` and a dividend yield that the feed is not
currently returning for most tickers. With one test there is no honest verdict. **It used to
print 100/100 and BUY AND HOLD on that single test**, which is how VTI came to be recommended on
a number that had silently failed to convert units.

Making funds genuinely evaluable needs more inputs fetched and tested — fund assets, tracking
difference, distribution history, and a real yield computed for the bond funds. Until then the
tool abstains instead of guessing, which means **it is currently a stock and REIT screener
first and a fund screener only in the weakest sense.**

The score also now shows `n/a` while abstaining, because a 100 beside an abstention implied
perfection where there was no evidence.

---

## Known weakness: the score has no denominator

A stock is tested on nine or ten criteria, a REIT on five or six. Both can print **100/100**,
which makes them look equally strong when they are not remotely equal evidence. **A 100 from 2
tests is not an 80 from 10.** The header now carries its denominator — `score 100/100 (1/1 tested)`
— and anything under four evaluated criteria abstains outright. Cross-class ranking still needs
care even with this in place.

---

## Build

The compiler is not on PATH and **must** be:

```bash
export PATH="/c/msys64/mingw64/bin:$PATH"

g++ -std=c++17 -O2 cheapscan.cpp -o cheapscan.exe \
    -I'C:/msys64/mingw64/include' -L'C:/msys64/mingw64/lib' -lcurl \
    -static-libgcc -static-libstdc++
```

Without that PATH, `cc1plus` dies with **exit 1 and zero output** — no error, no file. Pass
`-I`/`-L` as native `C:/...` paths, never `/c/...`.

libcurl is linked **dynamically**; its DLL closure must sit beside the exe — including
`libwinpthread-1.dll` and `zlib1.dll`, whose absence is exit code 127 with no message. The CA
bundle (`ca-bundle.crt`) must also ship, or every HTTPS call fails with curl error 77.

---

## The CopperSpice GUI: blocked, with evidence

CopperSpice 2.1 is installed at `C:\CopperSpice` and the code **compiles and links** against it
with `-std=c++20` (it uses concepts and `char8_t`; moc is not needed — CopperSpice replaced it
with template-based signals, which is why lambda `connect()` works with no preprocessing).

**Its DLLs will not load.** `LoadLibrary` on `libCsCore2.1.dll` returns error **127, "The
specified procedure could not be found"**, even:

- from CopperSpice's own `bin` directory,
- with the correct mingw runtime beside it,
- with every named import verified present (`_Unwind_Resume`, `__emutls_get_address`,
  `pthread_*` all resolve; **zero missing symbols from libstdc++**).

This is a build/runtime ABI mismatch inside the CopperSpice installation itself, not something
that can be fixed by copying DLLs. Options, in order of cost:

1. **Reinstall CopperSpice** built for this toolchain (MSYS2 mingw64, GCC 16, posix threads).
2. **Build CopperSpice from source** with cmake — both are present — then the GUI compiles
   unchanged.
3. **A different toolkit.** No Qt5/Qt6/wx/GTK is installed; SDL2 is, but that would mean
   hand-rolling widgets.

The GUI source is written and waiting on a working toolkit; the engine it needs is done.

---

## Not investment advice

A screen reads numbers. Buffett reads businesses.
