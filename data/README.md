# Market Data

Historical market data is **not** distributed with this repository. This
directory documents how to obtain, verify and import the LOBSTER sample
datasets used by the historical replay tooling, and records the manifest of
the datasets the results in this repository were produced with.

## Getting the data (repeatable)

Download the public LOBSTER sample files (no account required for samples):

```bash
mkdir -p data/raw && cd data/raw
for f in AAPL_2012-06-21_1 AAPL_2012-06-21_5 MSFT_2012-06-21_1 MSFT_2012-06-21_5; do
    curl -L -o "LOBSTER_SampleFile_$f.zip" \
        "https://php.lobsterdata.com/info/sample/LOBSTER_SampleFile_$f.zip"
done
# Verify archives before extracting (each into its own directory):
for z in *.zip; do unzip -t "$z" || echo "BROKEN: $z"; done
mkdir -p ../extracted
for z in *.zip; do d="../extracted/${z%.zip}"; mkdir -p "$d"; unzip -oq "$z" -d "$d"; done
```

`data/raw/` and `data/extracted/` are git-ignored (see `.gitignore`); raw
market data and private traces never enter Git, CI artifacts or source
ZIPs.

If a download fails, check the provider's current sample catalogue
(https://php.lobsterdata.com/info/DataSamples.php) for updated links, or
use authorized local copies. **Never relabel synthetic input as
historical.**

## Pairing rules

Each depth is its own stream. Pair `message_N.csv` only with the
`orderbook_N.csv` from the same archive — the row counts must be equal and
row *k* of the message file corresponds to snapshot *k* of the orderbook
file (compare AFTER applying event *k*). `hft_replay manifest` prints and
checks the pairing.

## Units and semantics

* Prices are positive integers in units of **1/10,000 of a dollar**
  (5859400 = $585.94). `-9999999999` is a "dummy" placeholder price.
* Sizes are share counts (integers).
* Times are seconds since midnight, decimal, parsed to integer
  nanoseconds without floating point.
* Message event types: 1 submission, 2 partial cancel (in-place reduce,
  priority kept), 3 deletion, 4 visible execution, 5 hidden execution,
  6 trading halt, 7 other/auction. Direction: +1 buy side, −1 ask side.

## Manifest of the validated datasets

All four datasets: NASDAQ regular session 2012-06-21, 09:30–16:00
(34200000000000–57600000000000 ns since midnight). Source: LOBSTER public
sample catalogue. SHA-256 of the archives as downloaded:

| Archive | SHA-256 | Bytes | Rows | Depth |
| --- | --- | ---: | ---: | ---: |
| LOBSTER_SampleFile_AAPL_2012-06-21_1.zip | b50994786f2996ae3c349d6b11a07b412c981a417a17ece44f068f9e12e45058 | 1,524,190 | 118,497 | 1 |
| LOBSTER_SampleFile_AAPL_2012-06-21_5.zip | 46419dd0d6106be5fcf43600ccd08b2ba5d4cfb76284f1c58773537a3adac50 | 4,791,006 | 301,587 | 5 |
| LOBSTER_SampleFile_MSFT_2012-06-21_1.zip | 613f9638c95b4b04894d046f784ac7bb7cbc0744f5bd873ee2d67d2cb7570928 | 4,538,893 | 411,409 | 1 |
| LOBSTER_SampleFile_MSFT_2012-06-21_5.zip | 94e65c07786b8d54712fe9a12aee29d51f418d402e96b6e21b4af0d0bd44131d | 7,515,038 | 595,800 | 5 |

Per-dataset facts (`hft_replay manifest` reproduces these):

| Dataset | Price range (1/10k$) | Type 1 | 2 | 3 | 4 | 5 | 6 | 7 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| AAPL L1 | 5,774,500 – 5,882,200 | 54,818 | 252 | 28,437 | 23,658 | 11,332 | 0 | 0 |
| AAPL L5 | 5,774,500 – 5,882,200 | 143,822 | 2,324 | 120,451 | 23,658 | 11,332 | 0 | 0 |
| MSFT L1 | (run `hft_replay manifest`) | | | | | | | |
| MSFT L5 | (run `hft_replay manifest`) | | | | | | | |

Note: the L1 and L5 message streams of the same symbol/day are DIFFERENT
message sets (LOBSTER emits the full message stream per requested level;
the L5 file contains more events because more of the book is visible).

## Running the checks

```bash
# fixtures only (no data needed; runs in normal CI):
./build-release/hft_replay fixtures

# historical checks (need data/extracted populated as above):
D=data/extracted
./build-release/hft_replay reconstruct $D/LOBSTER_SampleFile_AAPL_2012-06-21_1/AAPL_2012-06-21_34200000_57600000_message_1.csv $D/LOBSTER_SampleFile_AAPL_2012-06-21_1/AAPL_2012-06-21_34200000_57600000_orderbook_1.csv
./build-release/hft_replay differential $D/LOBSTER_SampleFile_AAPL_2012-06-21_5/AAPL_2012-06-21_34200000_57600000_message_5.csv $D/LOBSTER_SampleFile_AAPL_2012-06-21_5/AAPL_2012-06-21_34200000_57600000_orderbook_5.csv
```

See [docs/6_Data_And_Validation.md](../docs/6_Data_And_Validation.md) for
the validation results, known limitations (cold start, hidden executions,
L5 visibility boundary) and the interpretation guide.
