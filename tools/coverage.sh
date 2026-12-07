#!/bin/sh
# Builds with source-based coverage, runs every test, and writes the llvm-cov report that
# SonarCloud reads. Also prints a per-file summary.
#
# Usage: tools/coverage.sh <build-dir> <report-file> [cmake options...]
set -eu
build=$1 report=$2
shift 2
repo=$(cd "$(dirname "$0")/.." && pwd)

# llvm-cov and llvm-profdata of the same revision as the Foundation's pinned Clang.
revision=llvmorg-24-init-3796-g20e97c4b-27
sha256=27d0a8293d58ae2fb74f8f9cad32bb52f9a6f4aa67bfc5d4c659a58a9ac7d3c1
tools=${FOUNDATION_TOOLCHAIN_DIR:-$HOME/.cache/foundation-toolchain}/llvm-code-coverage-$revision
if [ ! -x "$tools/bin/llvm-cov" ]; then
  mkdir -p "$tools"
  curl --proto '=https' --tlsv1.2 -sSfL -o "$tools/archive.tar.xz" \
    "https://commondatastorage.googleapis.com/chromium-browser-clang/Linux_x64/llvm-code-coverage-$revision.tar.xz"
  echo "$sha256  $tools/archive.tar.xz" | sha256sum -c - >/dev/null
  tar -C "$tools" -xJf "$tools/archive.tar.xz"
  rm "$tools/archive.tar.xz"
fi

flags="-fprofile-instr-generate -fcoverage-mapping"
cmake -S "$repo" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
  -DCMAKE_CXX_FLAGS="$flags" -DCMAKE_EXE_LINKER_FLAGS="$flags -fuse-ld=lld" "$@"
cmake --build "$build"

rm -rf "$build/profiles"
mkdir -p "$build/profiles"
profiles=$(cd "$build/profiles" && pwd)
LLVM_PROFILE_FILE="$profiles/%m-%p.profraw" ctest --test-dir "$build" --output-on-failure --timeout 300
"$tools/bin/llvm-profdata" merge -sparse "$profiles"/*.profraw -o "$profiles/merged.profdata"

# Every program that holds project code, so that code no test links counts as uncovered.
# llvm-cov takes the first program as an argument and the others as -object.
objects="$build/miniswe"
for program in "$build"/*_unittests "$build"/*_integration_tests; do
  objects="$objects -object $program"
done
# shellcheck disable=SC2086  # the list is meant to be split
"$tools/bin/llvm-cov" show $objects -instr-profile="$profiles/merged.profdata" "$repo/src" >"$report"
# shellcheck disable=SC2086
"$tools/bin/llvm-cov" report $objects -instr-profile="$profiles/merged.profdata" "$repo/src"
