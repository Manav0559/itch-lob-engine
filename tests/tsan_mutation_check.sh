#!/usr/bin/env bash
# Mutation test for ThreadSanitizer coverage of concurrency::SpscRing.
#
# A green TSan run only means something if TSan would have gone red on a
# real bug. This script proves that for the ring's memory orderings: it
# builds tests/tsan_mutation_driver.cpp once against the real header (must
# be race-free) and once per mutant, where each mutant weakens exactly ONE
# acquire or release to relaxed. Every mutant must produce a TSan data-race
# report; a mutant that passes means TSan (or the driver) cannot see that
# ordering, and the script fails.
#
# Usage: tests/tsan_mutation_check.sh        (from the repo root; needs a
#        TSan-capable clang++, e.g. Apple clang or clang on Linux)
set -euo pipefail

CXX="${CXX:-clang++}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

HDR=include/concurrency/spsc_ring.hpp

# Each mutant: a description and an exact, unique string replacement.
MUTANT_NAMES=(
  "push: tail_ store release -> relaxed (slot write not published)"
  "pop: tail_ load acquire -> relaxed (slot read may see stale data)"
  "pop: head_ store release -> relaxed (producer may overwrite a slot still being read)"
  "push: head_ load acquire -> relaxed (producer may overwrite a slot still being read)"
)
MUTANT_FROM=(
  "tail_.store(tail + 1, std::memory_order_release)"
  "tail_cache_ = tail_.load(std::memory_order_acquire)"
  "head_.store(head + 1, std::memory_order_release)"
  "head_cache_ = head_.load(std::memory_order_acquire)"
)
MUTANT_TO=(
  "tail_.store(tail + 1, std::memory_order_relaxed)"
  "tail_cache_ = tail_.load(std::memory_order_relaxed)"
  "head_.store(head + 1, std::memory_order_relaxed)"
  "head_cache_ = head_.load(std::memory_order_relaxed)"
)

build_and_run() {  # $1 = include dir, $2 = output binary; echoes "race" or "clean"
  "$CXX" -std=c++20 -O1 -g -fsanitize=thread -I"$1" \
    "$ROOT/tests/tsan_mutation_driver.cpp" -o "$2" -lpthread
  if TSAN_OPTIONS="halt_on_error=0 exitcode=66" "$2" >"$2.log" 2>&1; then
    echo clean
  elif grep -q "ThreadSanitizer: data race" "$2.log"; then
    echo race
  else
    echo "unexpected failure:" >&2
    cat "$2.log" >&2
    exit 1
  fi
}

fail=0
echo "== baseline (unmodified header)"
result="$(build_and_run "$ROOT/include" "$WORK/baseline")"
if [[ "$result" != clean ]]; then
  echo "FAIL: TSan reports a race on the real SpscRing"
  cat "$WORK/baseline.log"
  exit 1
fi
echo "   clean, as required"

for i in "${!MUTANT_NAMES[@]}"; do
  echo "== mutant $((i + 1)): ${MUTANT_NAMES[$i]}"
  dir="$WORK/m$i/include"
  mkdir -p "$dir"
  cp -R "$ROOT/include/." "$dir/"
  python3 - "$dir/concurrency/spsc_ring.hpp" "${MUTANT_FROM[$i]}" "${MUTANT_TO[$i]}" <<'PY'
import sys
path, old, new = sys.argv[1:4]
src = open(path).read()
if src.count(old) != 1:
    sys.exit(f"mutation target not found exactly once: {old!r}")
open(path, "w").write(src.replace(old, new))
PY
  result="$(build_and_run "$dir" "$WORK/m$i/bin")"
  if [[ "$result" == race ]]; then
    echo "   TSan caught it"
  else
    echo "   FAIL: TSan did NOT report a race for this mutant"
    fail=1
  fi
done

[[ $fail == 0 ]] && echo "OK: baseline clean, all ${#MUTANT_NAMES[@]} mutants detected"
exit $fail
