#!/bin/sh
# Packs miniswe and the test programs of a cross build, to run them on the target CPU:
# unpack at the same path as the build directory, then `ctest --test-dir <build-dir>`.
#
# Usage: tools/pack-tests.sh <build-dir> <archive.tar.gz>
set -eu
build=$1 archive=$2
strip=$(sed -n 's/^CMAKE_STRIP:FILEPATH=//p' "$build/CMakeCache.txt")
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
for program in "$build/miniswe" "$build"/*_tests "$build"/*_unittests; do
  "$strip" -o "$stage/${program##*/}" "$program"
done
cp "$build/CTestTestfile.cmake" "$stage/"
tar -C "$stage" -czf "$archive" .
