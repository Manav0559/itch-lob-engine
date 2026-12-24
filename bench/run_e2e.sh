#!/usr/bin/env bash
# Reproduces every number in docs/benchmarks-e2e.md: a full NASDAQ ITCH 5.0 day
# (12302019, NASDAQ's free public sample) replayed end to end through
# bench_e2e, decode -> book, in each configuration of the matrix below.
#
# Usage (from the repo root):
#   bench/run_e2e.sh [data_dir] [out_dir]
#     data_dir  where 12302019.NASDAQ_ITCH50.gz lives / gets fetched (default: data)
#     out_dir   where CSVs + log are written (default: bench)
#
# Env knobs: RUNS (default 5), WARMUP (default 1), PREFIX_BYTES (default 512 MiB),
# SKIP_FETCH=1 (fail instead of downloading), KEEP_RAW=1 (don't delete the
# decompressed file at the end).
#
# Disk: ~3.5 GB for the .gz plus ~8 GB for the decompressed file. The raw file
# is deleted at the end unless KEEP_RAW=1. Neither is ever committed
# (.gitignore covers *.gz, *.NASDAQ_ITCH50 and data/).
set -euo pipefail

DATA_DIR="${1:-data}"
OUT_DIR="${2:-bench}"
RUNS="${RUNS:-5}"
WARMUP="${WARMUP:-1}"
PREFIX_BYTES="${PREFIX_BYTES:-536870912}"
DAY=12302019
GZ="${DATA_DIR}/${DAY}.NASDAQ_ITCH50.gz"
RAW="${DATA_DIR}/${DAY}.NASDAQ_ITCH50"
# SHA-256 of NASDAQ's published 12302019.NASDAQ_ITCH50.gz (3,524,013,057 bytes),
# as recorded in this repo's research/data/SHA256SUMS (PR #24) and re-verified
# on the download used for docs/benchmarks-e2e.md.
SHA256=ef03df46a27e6bda4dead017f84c2e3979df7211f02c7868b51d53fceb99c689
# The subset row: a typical single-strategy universe of liquid names.
TICKERS="AAPL,MSFT,AMZN,GOOGL,GOOG,FB,TSLA,NVDA,INTC,CSCO,AMD,NFLX,QQQ,SPY"

mkdir -p "$DATA_DIR" "$OUT_DIR"

if [[ ! -f "$GZ" ]]; then
  [[ "${SKIP_FETCH:-0}" == 1 ]] && { echo "missing $GZ" >&2; exit 1; }
  bench/fetch_itch_day.sh "$DAY" "$DATA_DIR"
fi
echo "verifying sha256 of $GZ ..."
echo "${SHA256}  ${GZ}" | shasum -a 256 -c -

if [[ ! -f "$RAW" ]]; then
  echo "decompressing to $RAW (streamed, never fully in memory) ..."
  gzip -dc "$GZ" > "$RAW.tmp" && mv "$RAW.tmp" "$RAW"
fi

cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >/dev/null
cmake --build build --target bench_e2e -j2

CSV="$OUT_DIR/results_e2e_runs.csv"
SUMMARY="$OUT_DIR/results_e2e_summary.csv"
LAT="$OUT_DIR/results_e2e_latency.csv"
ENV_TXT="$OUT_DIR/results_e2e_env.txt"
LOG="$OUT_DIR/results_e2e_log.txt"
rm -f "$CSV" "$SUMMARY" "$LAT" "$LOG"

{
  echo "date_utc: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "git: $(git rev-parse --short HEAD)$(git diff --quiet || echo '-dirty')"
  echo "input: $GZ sha256=$SHA256 gz_bytes=$(wc -c < "$GZ" | tr -d ' ') raw_bytes=$(wc -c < "$RAW" | tr -d ' ')"
  echo "runs: $RUNS measured after $WARMUP warm-up; prefix_bytes: $PREFIX_BYTES"
  echo "uname: $(uname -srm)"
  if [[ "$(uname)" == Darwin ]]; then
    echo "os: macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion))"
    echo "cpu: $(sysctl -n machdep.cpu.brand_string), $(sysctl -n hw.perflevel0.physicalcpu)P+$(sysctl -n hw.perflevel1.physicalcpu)E cores"
    echo "ram_bytes: $(sysctl -n hw.memsize)"
    echo "page_size: $(pagesize)"
    echo "power: $(pmset -g batt | head -1 | sed "s/.*'\(.*\)'.*/\1/")"
  else
    echo "cpu: $(lscpu | awk -F: '/Model name/{gsub(/^ +/,"",$2);print $2}')"
    echo "ram_bytes: $(awk '/MemTotal/{print $2*1024}' /proc/meminfo)"
    echo "page_size: $(getconf PAGESIZE)"
  fi
  echo "compiler: $(c++ --version | head -1)"
  echo "compile_command: $(python3 -c 'import json;print(next(e["command"] for e in json.load(open("build/compile_commands.json")) if e["file"].endswith("bench_e2e_main.cpp")))')"
  echo "zlib: $(python3 -c 'import zlib;print(zlib.ZLIB_RUNTIME_VERSION)') (python runtime; the binary links the system zlib)"
} | sed "s#${PWD}#.#g; s#${HOME}#~#g" > "$ENV_TXT"
cat "$ENV_TXT"

run() {  # run <label> <input> <mode> [extra args...]
  local label="$1" input="$2" mode="$3"; shift 3
  echo "=== $label" | tee -a "$LOG"
  ./build/bench_e2e --input "$input" --mode "$mode" --runs "$RUNS" --warmup "$WARMUP" \
    --label "$label" --csv "$CSV" --summary-csv "$SUMMARY" --latency-csv "$LAT" "$@" \
    2>&1 | tee -a "$LOG"
}

# Full day, decompressed file, mmap. The file is larger than the page cache
# can hold on an 8 GB machine, so every pass re-reads it from SSD; the
# resident_frac_before column records how much was cached at each start.
run full_mmap_touch      "$RAW" touch
run full_mmap_decode     "$RAW" decode
run full_mmap_book       "$RAW" book          # headline
run full_mmap_subset     "$RAW" subset --tickers "$TICKERS"
run full_mmap_pipeline   "$RAW" pipeline
run full_mmap_latency    "$RAW" latency
# Full day, decompressed file, plain read() into a reused 8 MiB buffer.
run full_read_touch      "$RAW" touch    --io read
run full_read_decode     "$RAW" decode   --io read
run full_read_book       "$RAW" book     --io read
run full_read_pipeline   "$RAW" pipeline --io read
# Full day, streaming gunzip (zlib inflate inside the timed region).
run full_gz_decode       "$GZ"  decode
run full_gz_book         "$GZ"  book
run full_gz_pipeline     "$GZ"  pipeline
# Hot prefix: the first PREFIX_BYTES of the same day (the opening part of the
# session), small enough to stay in the page cache next to the books on an
# 8 GB machine, warmed by the warm-up pass. resident_frac_before shows whether
# it really stayed cached. This is the only row that isolates CPU cost from
# SSD reads. (A 2 GiB prefix was tried first: only ~45-50% of it stayed
# resident on the 8 GB dev machine, so it was not a hot-cache measurement.)
run prefix_hot_touch     "$RAW" touch    --prefix-bytes "$PREFIX_BYTES"
run prefix_hot_decode    "$RAW" decode   --prefix-bytes "$PREFIX_BYTES"
run prefix_hot_book      "$RAW" book     --prefix-bytes "$PREFIX_BYTES"
run prefix_hot_pipeline  "$RAW" pipeline --prefix-bytes "$PREFIX_BYTES"

# Correctness reference, not a speed row: one pass with the std::map
# OrderBook, which has no price window or tick grid, to show how many of
# LadderBook's unknown_refs are LadderBook rejections rather than feed gaps.
RUNS=1 WARMUP=0 run ref_mmap_book_map "$RAW" book --book map

if [[ "${KEEP_RAW:-0}" != 1 ]]; then
  rm -f "$RAW"
  echo "deleted $RAW (set KEEP_RAW=1 to keep it)"
fi
echo "wrote $CSV $SUMMARY $LAT $ENV_TXT $LOG"
