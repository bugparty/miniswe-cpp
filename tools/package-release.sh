#!/bin/sh
# Packs a Release build of miniswe with the license notices it must ship with, and fails
# if the binary would no longer run on old distributions.
#
# Usage: tools/package-release.sh <build-dir> <version> <output-dir>
set -eu
build=$1 version=$2 out=$3
repo=$(cd "$(dirname "$0")/.." && pwd)
foundation=$build/foundation-package/foundation-prebuilt
arch=$(sed -n 's/^FOUNDATION_ARCH:STRING=//p' "$build/CMakeCache.txt")
strip=$(sed -n 's/^CMAKE_STRIP:FILEPATH=//p' "$build/CMakeCache.txt")
name=miniswe-$version-linux-$arch
stage=$out/$name

rm -rf "$stage"
mkdir -p "$stage/licenses"
cp "$build/miniswe" "$stage/miniswe"
"$strip" "$stage/miniswe"  # the host's strip may not know the target CPU

# Promise of the release: Linux with glibc 2.17 or newer.
newest=$(readelf --version-info -W "$stage/miniswe" | grep -oE 'GLIBC_[0-9.]+' | cut -d_ -f2 | sort -uV | tail -1)
if [ "$(printf '%s\n2.17\n' "$newest" | sort -V | tail -1)" != 2.17 ]; then
  echo "error: needs glibc $newest, newer than 2.17" >&2
  exit 1
fi
for library in $(readelf -d "$stage/miniswe" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'); do
  case $library in
    libc.so.6 | libm.so.6 | libdl.so.2 | libpthread.so.0 | libgcc_s.so.1 | ld-linux-x86-64.so.2 | ld-linux-aarch64.so.1) ;;
    *) echo "error: unexpected shared library $library" >&2; exit 1 ;;
  esac
done

cp "$repo/README.md" "$repo/LICENSE" "$stage/"
cp "$repo/THIRD_PARTY_NOTICES.md" "$stage/licenses/miniswe-THIRD_PARTY_NOTICES.md"
cp "$foundation/LICENSE" "$stage/licenses/chromium-foundation-LICENSE"
cp "$foundation/NAIVEPROXY-LICENSE" "$foundation/THIRD_PARTY_NOTICES" "$stage/licenses/"

tar -C "$out" -czf "$out/$name.tar.gz" --owner=0 --group=0 "$name"
(cd "$out" && sha256sum "$name.tar.gz" >"$name.tar.gz.sha256")
rm -rf "$stage"
echo "$out/$name.tar.gz (glibc >= $newest)"
