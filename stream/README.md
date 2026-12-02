# CheapScan Stream

A CopperSpice 2.1 desktop app that streams what is trading **under $15**, fifteen symbols at a
time, rotating on a fixed cadence. It is the live counterpart to `cheapscan.exe`, which answers a
different question ("is this a good business at a good price") one symbol at a time.

## Run

```
stream\CheapScanStream.exe                       # normal window
stream\CheapScanStream.exe --pins F,AAL          # start with two symbols pinned
stream\CheapScanStream.exe --theme Nord          # pick a theme
stream\CheapScanStream.exe --max 8 --minvol 500000 --interval 5
```

Headless modes, which exist because a GUI nobody is looking at is not evidence:

```
--selftest            fetch the universe and one batch, print counts, exit non-zero on failure
--probe 60            run the stream for N seconds and print every rotation
--search ford         query the Yahoo search endpoint used by the search box
--shot out.png        render the window offscreen and save a screenshot
--list-themes         list themes found in themes/
```

## What it does

- **Universe**: `api.nasdaq.com/api/screener/stocks?download=true` — every US listing with price,
  volume, market cap, sector. Filtered to price <= max, volume >= min, and junk removed (warrants,
  rights, units, notes, preferred, depositary receipts). Sorted by volume, capped at 600 symbols.
  Reloaded on demand and automatically every 30 minutes.
- **Quotes**: Yahoo `v7/finance/quote` in **one request per 15 symbols**, authenticated with the
  crumb handshake (`fc.yahoo.com` for the cookie, then `/v1/test/getcrumb`). A 401 re-handshakes.
- **Rotation**: every `--interval` seconds the next 15 symbols are quoted. 600 symbols / 15 = 40
  batches, so a full pass takes about 6.7 minutes at the default 10s.
- **Pins**: search any ticker, press Pin, and it stays at the top and refreshes every cycle. Pinned
  rows do not consume one of the 15 rotating slots.
- **Table**: last, change %, change $, volume, market cap, day range, 52-week range, distance from
  the 52-week high, sector, and age of the quote in seconds (so a stale row is visible rather than
  pretending to be live). Click any header to sort.

## Architecture (why it is shaped this way)

Networking runs on one worker thread with its own curl handle; results are published into a
mutex-guarded snapshot that a 300 ms `QTimer` polls. There are no cross-thread signals, which
CopperSpice makes awkward, and the GUI thread never blocks on a socket.

```cpp
// the worker's loop, simplified
if (needUniverse) fetchUniverse(http);        // Nasdaq
if (hasQuery)     doSearch(http);             // Yahoo search
if (!paused && now >= nextTick) {
    buildBatch();                             // pins + next 15
    fetchQuotes(http, batch);                 // one Yahoo request
    nextTick = now + interval;
}
```

## Reports: XLSX and PDF

Two toolbar buttons, **Export XLSX** and **Export PDF**, write whatever the table is showing to
`stream/exports/cheapscan_<date>_<time>.<ext>`. Both files are written by the app itself: no Python,
no Office, no library, no temp files.

- **XLSX** — three sheets. `Stream` is the batch on screen (symbol, name, last, change, volume, cap,
  day range, 52-week range, distance off the high, sector, quote age, pinned). `All quoted` is every
  symbol the session has quoted so far, sorted by change. `Settings` records the filters, batch
  position and the data sources at the moment of export.
- **PDF** — A4 landscape: a summary line (gainers, losers, average move, interval), then the table
  with last price and change coloured by direction, and the source line in the footer.

Headless equivalents, used for testing and for scheduled reports:

```
CheapScanStream.exe --export-xlsx out.xlsx --export-pdf out.pdf
CheapScanStream.exe --export-pdf out.pdf --max 8 --minvol 500000
```

Both wait for one batch of quotes, then exit non-zero if a file could not be written.

### How they are built

An `.xlsx` is a ZIP of XML parts; a `.pdf` is a header, indirect objects and a cross-reference
table. The app writes both by hand: a stored (uncompressed) ZIP writer with CRC32, seven XML parts
using inline strings, and fixed PDF object numbering (1 catalog, 2 pages, 3-4 fonts, then one content
stream and page object per page). The reason is the single-exe rule — libxlsxwriter or libharu would
put DLLs beside an app that currently needs none.

## Build

`../build_stream.sh`. Two traps worth knowing:

1. **Only the 13.3 toolchain works.** CopperSpice's Windows DLLs import `__cxa_thread_atexit`,
   which GCC 14/15/16 no longer export; with any other compiler `LoadLibrary` fails with error 127.
   Use `F:/Toolchains/cs_mingw_13.3/bin/g++.exe`.
2. **Do not add `-LC:/msys64/mingw64/lib` for libcurl.** ld then picks MSYS's `libmingw32` and the
   link dies with `undefined reference to _gnu_exception_handler` and `mingw_initcharmax`. Pass
   `C:/msys64/mingw64/lib/libcurl.dll.a` as an absolute path instead.

The platform plugin must sit in `stream/platforms/CsGuiWin2.1.dll`, not beside the exe.

## Limits, stated plainly

- Quotes are Yahoo's, not an exchange feed. They are usually current for US majors and can be
  delayed or missing for thin listings; the AGE column tells you how old each row is.
- The Nasdaq screener's price is a snapshot, so a symbol can drift below the filter between reloads
  (BURU shows at $0.29 on a $0.30 floor for that reason).
- Volume filter is daily volume, not dollar volume, so a $0.50 stock with 30M shares ranks above a
  $14 stock with 2M shares.
- No persistence: pins and filters reset when the app closes.
- Not investment advice. A stream shows what is trading; it says nothing about what a business is
  worth — that is what the CLI's eleven criteria are for.
