#!/usr/bin/env bash
# Downloads the NASDAQ TotalView-ITCH 5.0 sample day used by this study from
# NASDAQ's public, free sample archive (https://emi.nasdaq.com/ITCH/) and
# verifies it against the committed checksum. The raw file (~3.5 GB gzipped)
# is gitignored; never commit it.
#
#   research/fetch_data.sh [day]        default day = 12302019
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DAY="${1:-12302019}"
OUT="$HERE/data"
FILE="$OUT/$DAY.NASDAQ_ITCH50.gz"
mkdir -p "$OUT"

verify() {
  (cd "$OUT" && grep " $DAY.NASDAQ_ITCH50.gz\$" SHA256SUMS | shasum -a 256 -c -)
}

if [[ -f "$FILE" ]] && verify; then
  echo "already present and verified: $FILE"
  exit 0
fi
"$HERE/../bench/fetch_itch_day.sh" "$DAY" "$OUT"
verify
