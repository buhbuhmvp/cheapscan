# CheapScan port spec

Five implementations must agree on the DECISION, not on the prose. This file is the contract;
`cheapscan.cpp` in `F:/Projects/CheapStockScanner` is the reference and wins any disagreement.

## Modes (every port)

```
cheapscan <SYMBOL>              one report
cheapscan --search "text"       find symbols (Yahoo search endpoint)
cheapscan --scan <universe>     scan a predefined universe, one line per symbol
cheapscan --csv out.csv         write rows to CSV
cheapscan --gui                 serve a local web UI on loopback and open the browser
cheapscan --selftest            run the parity oracle below and exit non-zero on drift
```

`--gui` is a local HTTP server plus a browser UI, used for every port. Native toolkits are
not the point here and cost days per language: there is no Tk in this Ruby install, and a
per-language toolkit would make five different apps instead of five copies of one.

## Data sources

| what | where |
|---|---|
| auth | `GET https://fc.yahoo.com` for cookies, then `GET /v1/test/getcrumb` for the crumb |
| fundamentals | `query1.finance.yahoo.com/v10/finance/quoteSummary/{S}?modules=...&crumb=` |
| price | `query1.finance.yahoo.com/v8/finance/chart/{S}` |
| 10-year Treasury | `v8/finance/chart/%5ETNX` -> `regularMarketPrice` (percent) |
| search | `query1.finance.yahoo.com/v1/finance/search?q=` |

If the crumb exchange fails, report it: a 401 from quoteSummary is an auth problem, not a
missing-data problem, and the two produce very different verdicts.

## The eleven criteria

Each is `tested`, `passed`, `value`, `threshold`. Untested criteria are NEVER counted as
passes.

| # | name | pass when | threshold |
|---|---|---|---|
| 1 | Return on equity | roe >= 15% | 15 |
| 2 | Debt vs earnings | total_debt / net_income <= 5 (fallback: debt/equity <= 100% when net income <= 0) | 5 |
| 3 | Net profit margin | margin >= 10% | 10 |
| 4 | Free cash flow | fcf > 0 | 0 |
| 5 | Earnings growth | g > 0 | 0 |
| 6 | Current ratio | >= 1.0 (omitted entirely if not reported) | 1.0 |
| 7 | Not in freefall | price/52w_high - 1 > -60% | -60 |
| 8 | Margin of safety | >= 25% | 25 |
| 9 | Earnings repeatable | forward_pe / trailing_pe <= 1.25 | 1.25 |
| 10 | Trailing P/E | pe < 25 | 25 |
| 11 | Dividend covered by earnings | only if yield > 0; payout <= 80% | 80 |

## Intrinsic value (criterion 8)

Gordon growth on owner earnings, BUFFETT'S way: discounted at the 10-year Treasury, with no
added risk premium.

```
discount = treasury_10y > 2.0 ? treasury_10y/100 : 0.045
g        = growth/100, floored at 0, capped at discount-0.02
iv       = fcf * (1+g) / (discount - g) / shares
margin_of_safety = (1 - price/iv) * 100
```

Requires `fcf > 0`, `shares > 0`, `price > 0`; otherwise criterion 8 is untested.

## Verdict

```
score = 100 * passed / tested          (tested = passed + failed)

earnings_repeatable = criterion 9 did not fail
critical_ok = has_intrinsic && MoS >= 25 && roe >= 15 && fcf > 0 && earnings_repeatable

tested < 4                  -> PASS + "abstention, not a rejection" warning
critical_ok && failed == 0  -> BUY AND HOLD
critical_ok && failed <= 1  -> BUY AND HOLD + "one secondary criterion failed" warning
otherwise                   -> PASS
```

The minimum-evidence gate exists because VTI once scored 100/100 on ONE test that had failed
to convert units. One test is not a verdict.

## Parity oracle

Self-test vector (`--selftest`), captured from the reference binary:

```
SYMBOL KO, treasury ~4.99%
9 passed, 2 failed, 0 untested, score 82
ROE 40.6 | debt 2.8y | margin 28.7 | fcf 4.38B | growth 8.3
current ratio 1.37 | off 52w high -3% | PE 27.3 trailing / 26.2 forward | payout 62
intrinsic 52.46 | margin of safety -76% | verdict PASS
```

Assert: verdict, passed/failed counts, intrinsic within $0.75, ROE within 0.5, P/E within 0.3.
Live market data moves, so the oracle is checked on a tolerance and the counts are the real test.

## Packaging truth per language (this machine)

| port | exe | how |
|---|---|---|
| C++ | real native exe | `g++ -std=c++17 -O2 -lcurl` (MSYS2, not on PATH) |
| Rust | real native exe | `cargo build --release` |
| Python | real exe, interpreter bundled | `pyinstaller --onefile` |
| Ruby | launcher exe + script | no `ocra`/`ruby-packer`/`upx` here; a compiled launcher that spawns the script is what is honestly available |
| Rails | NOT POSSIBLE | Rails is not installed (broken shims) and a Rails app cannot be compiled to a standalone binary - it needs a Ruby runtime plus gems. The Ruby web GUI covers the same ground. |
