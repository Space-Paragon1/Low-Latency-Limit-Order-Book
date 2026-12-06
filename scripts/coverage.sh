#!/usr/bin/env bash
# Source-based code coverage report (llvm-cov) for a Clang build.
#
#   cmake -S . -B build-cov -DCMAKE_CXX_COMPILER=clang++ -DLOB_ENABLE_COVERAGE=ON -DLOB_BUILD_BENCHMARKS=OFF
#   cmake --build build-cov
#   LLVM_PROFILE_FILE="$PWD/build-cov/profiles/%p-%m.profraw" ctest --test-dir build-cov
#   scripts/coverage.sh build-cov [MIN_LINE_PERCENT]
#
# Covers the shipped code (include/, src/, apps/) as exercised by the test
# suite, the replay tool and the gateway binary.  Writes BUILD/coverage.txt
# and an HTML report in BUILD/coverage-html, appends a summary to the GitHub
# Actions job summary when run there, and fails if line coverage is below
# MIN_LINE_PERCENT (default 0).
set -euo pipefail

build=${1:?usage: coverage.sh BUILD_DIR [MIN_LINE_PERCENT]}
min=${2:-0}
root=$(cd "$(dirname "$0")/.." && pwd)

# The llvm-cov / llvm-profdata that match the compiler: from its own bin
# directory (Linux), else via xcrun (Apple Clang), else from PATH.
compiler=$(sed -n 's/^CMAKE_CXX_COMPILER:[A-Z]*=//p' "$build/CMakeCache.txt")
llvm_bin=$(dirname "$(readlink -f "$(command -v "$compiler")")")
tool() {
    local name=$1
    shift
    if [ -x "$llvm_bin/$name" ]; then
        "$llvm_bin/$name" "$@"
    elif command -v xcrun > /dev/null 2>&1; then
        xcrun "$name" "$@"
    else
        "$name" "$@"
    fi
}

shopt -s nullglob
profiles=("$build"/profiles/*.profraw)
if [ ${#profiles[@]} -eq 0 ]; then
    echo "coverage.sh: no profiles in $build/profiles (run the tests with LLVM_PROFILE_FILE set)" >&2
    exit 1
fi
tool llvm-profdata merge -sparse "${profiles[@]}" -o "$build/lob.profdata"

objects=()
for b in lob_tests lob_main lob_gateway; do
    if [ -x "$build/$b" ]; then
        if [ ${#objects[@]} -eq 0 ]; then objects+=("$build/$b"); else objects+=(-object "$build/$b"); fi
    fi
done
args=("${objects[@]}" -instr-profile="$build/lob.profdata" -ignore-filename-regex='(^/usr/|(tests|benchmark|fuzz)/)')

tool llvm-cov report "${args[@]}" 2> /dev/null | sed "s|$root/||" > "$build/coverage.txt"
tool llvm-cov show "${args[@]}" -format=html -output-dir="$build/coverage-html" 2> /dev/null
cat "$build/coverage.txt"

# TOTAL columns: regions 2-4, functions 5-7, lines 8-10, branches 11-13.
total=$(awk '/^TOTAL/ { printf "Lines **%s**, functions **%s**, regions **%s**, branches **%s**", $10, $7, $4, $13 }' \
    "$build/coverage.txt")
lines=$(awk '/^TOTAL/ { sub("%", "", $10); print $10 }' "$build/coverage.txt")

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
    {
        echo "## Code coverage"
        echo
        echo "$total (floor: ${min}% of lines)"
        echo
        echo '```'
        cat "$build/coverage.txt"
        echo '```'
    } >> "$GITHUB_STEP_SUMMARY"
fi

echo
echo "$total" | tr -d '*'
if ! awk -v l="$lines" -v m="$min" 'BEGIN { exit !(l + 0 >= m + 0) }'; then
    echo "coverage.sh: line coverage ${lines}% is below the ${min}% floor" >&2
    exit 1
fi
