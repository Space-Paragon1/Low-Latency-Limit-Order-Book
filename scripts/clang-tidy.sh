#!/usr/bin/env bash
# Runs clang-tidy (config: .clang-tidy) over src/ and apps/ using BUILD_DIR's
# compile_commands.json; fails on any finding.
#
#   cmake -S . -B build -DCMAKE_CXX_COMPILER=clang++
#   scripts/clang-tidy.sh build
#
# CI pins the clang-tidy release (pip install clang-tidy==X) so results do
# not drift with the runner image.
set -euo pipefail

build=${1:?usage: clang-tidy.sh BUILD_DIR}
root=$(cd "$(dirname "$0")/.." && pwd)
tidy=${CLANG_TIDY:-clang-tidy}
extra=()
if [ "$(uname)" = Darwin ]; then
    extra+=(--extra-arg="-isysroot$(xcrun --show-sdk-path)")   # Apple's C++ headers live in the SDK
fi

cd "$root"
"$tidy" --version | head -2
files=$(git ls-files 'src/*.cpp' 'apps/*.cpp')
jobs=$(getconf _NPROCESSORS_ONLN 2> /dev/null || echo 4)
# shellcheck disable=SC2086
if printf '%s\n' $files | xargs -P "$jobs" -n 1 "$tidy" -p "$build" --quiet "${extra[@]}"; then
    echo "clang-tidy: clean ($(printf '%s\n' $files | wc -l | tr -d ' ') files)"
else
    echo "clang-tidy: findings above" >&2
    exit 1
fi
