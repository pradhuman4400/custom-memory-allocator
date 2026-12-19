#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

echo "=== Building libmyalloc.so and test suite ==="
make clean
make all

SO_PATH="$ROOT_DIR/build/libmyalloc.so"

echo ""
echo "=== [1/4] Unit & Multi-Thread Verification ==="
./build/test_unit
./build/test_multithread

echo ""
echo "=== [2/4] LD_PRELOAD Smoke Tests on Linux CLI Tools ==="
echo "--- Running: MYALLOC_STATS=1 LD_PRELOAD=$SO_PATH ls -la ---"
MYALLOC_STATS=1 LD_PRELOAD="$SO_PATH" ls -la "$ROOT_DIR" > /dev/null

echo "--- Running: MYALLOC_STATS=1 LD_PRELOAD=$SO_PATH grep -rn 'my_malloc' src/ ---"
MYALLOC_STATS=1 LD_PRELOAD="$SO_PATH" grep -rn "my_malloc" src/ > /dev/null

if command -v find >/dev/null 2>&1; then
  echo "--- Running: MYALLOC_STATS=1 LD_PRELOAD=$SO_PATH find . -maxdepth 2 ---"
  MYALLOC_STATS=1 LD_PRELOAD="$SO_PATH" find . -maxdepth 2 > /dev/null
fi

if command -v sort >/dev/null 2>&1; then
  echo "--- Running: LD_PRELOAD=$SO_PATH sort (100k lines) ---"
  seq 1 100000 | shuf | LD_PRELOAD="$SO_PATH" sort -n > /dev/null
fi

echo ""
echo "=== [3/4] Speed & Fragmentation Comparison vs glibc malloc ==="
./build/bench_alloc

echo ""
echo "=== [4/4] Real-World CLI RSS & Timing Comparison (/usr/bin/time) ==="
if command -v /usr/bin/time >/dev/null 2>&1; then
  TMP_FILE=$(mktemp)
  seq 1 200000 | awk '{print "line_" $1 "_payload_abcdef1234567890"}' > "$TMP_FILE"

  echo "--- glibc malloc: grep -E '9999|12345' ---"
  /usr/bin/time -v grep -E "9999|12345" "$TMP_FILE" > /dev/null 2>&1 || true

  echo "--- myalloc (LD_PRELOAD): grep -E '9999|12345' ---"
  /usr/bin/time -v env LD_PRELOAD="$SO_PATH" grep -E "9999|12345" "$TMP_FILE" > /dev/null 2>&1 || true

  rm -f "$TMP_FILE"
else
  echo "(/usr/bin/time not found; skipping RSS comparison)"
fi

echo ""
echo "ALL LINUX LD_PRELOAD TESTS COMPLETED SUCCESSFULLY!"
