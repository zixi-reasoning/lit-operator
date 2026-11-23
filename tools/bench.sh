#!/bin/sh
# bench.sh — hyperfine baselines for the LIT product
#
# Measures the two mechanisms that make this machine LIT rather than
# a plain A64 array:
#
#   broadcast  one shared A64 program, every core advancing
#   hamming    weighted Hamming over all 128 slots
#   both       broadcast plus Hamming
#
# These are C-simulation numbers, not a claim about silicon speed.  Run
# from anywhere.  No make; no network.

set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
build="$root/build/sw"
inc="$root/include"
lib="$root/lib/liblit.a"

command -v hyperfine >/dev/null 2>&1 || {
    echo "bench: hyperfine not found (brew install hyperfine)" >&2
    exit 1
}

"$root/sw/build.sh" >/dev/null
mkdir -p "$build"

cc -std=c11 -Wall -Wextra -Werror -O2 -I"$inc" \
   "$root/tools/bench_lit.c" "$lib" -o "$build/bench_lit"

cd "$root"

hyperfine --warmup 1 --runs 5 \
    -n "broadcast 400 steps" "$build/bench_lit broadcast 400" \
    -n "hamming 200 passes" "$build/bench_lit hamming 200" \
    -n "both 200/100" "$build/bench_lit both 200 100"
