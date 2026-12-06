#!/usr/bin/env bash
set -euo pipefail

if [[ $# -ne 8 ]]; then
  echo "usage: $0 RELEASE OUTPUT CROSS_PREFIX ADDRESS LLVM_READELF JOBS OPTIONS PATCH" >&2
  exit 2
fi

release="$1"
output="$2"
cross_prefix="$3"
address="$4"
llvm_readelf="$5"
jobs="$6"
options="$7"
patch_file="$8"
here="$(cd "$(dirname "$0")" && pwd)"
host="$(basename "$cross_prefix")"
host="${host%-}"

# Keep activated host-toolchain headers and Autoconf aliases out of the RV32 build.
unset CPP CXX LD AS NM OBJCOPY OBJDUMP CFLAGS CXXFLAGS CPPFLAGS LDFLAGS
unset build_alias host_alias target_alias

# Later patches change lines added by earlier ones. Always start from the
# pinned release so a rebuild can apply the series in the original order.
source_tree="$(mktemp -d "$output.build.XXXXXXXX")"
previous="$source_tree.previous"
cleanup() {
  if [[ -d "$previous" && ! -e "$output" ]]; then mv -T -- "$previous" "$output"; fi
  rm -rf -- "$source_tree" "$previous"
}
trap cleanup EXIT
cp -a "$release/." "$source_tree/"
if [[ -f "$source_tree/Makefile" ]]; then
  make -C "$source_tree" distclean >/dev/null 2>&1 || true
fi
rm -rf "$source_tree/obj"
install -m 0644 "$options" "$source_tree/localoptions.h"
# The release preserves trailing spaces in a few signature-call lines.
for source_patch in "$patch_file" "$here"/patches/dropbear-{sftp,cryptless}.patch; do
  if ! patch -l -d "$source_tree" -p1 --batch --forward <"$source_patch"; then
    echo "Dropbear patch does not apply cleanly: $source_patch" >&2
    exit 1
  fi
done
install -m 0644 "$here"/sftp/osplay-sftp.{c,h} "$source_tree/src/"

# SSH key exchange is CPU-bound under Tribe's cycle-level native C++ model.
# Optimizing this guest code for size makes Curve25519 take many times longer
# in wall time, while section garbage collection still keeps unused algorithms
# out of the embedded image.
(
  cd "$source_tree"
  CC="${cross_prefix}gcc" AR="${cross_prefix}ar" \
    RANLIB="${cross_prefix}ranlib" STRIP="${cross_prefix}strip" \
    CFLAGS="-O3 -fomit-frame-pointer -ffunction-sections -fdata-sections" \
    LDFLAGS="-Wl,--gc-sections -Wl,-Ttext-segment=$address" \
    ./configure --host="$host" --enable-static --disable-zlib \
      --disable-syslog --disable-lastlog --disable-utmp \
      --disable-utmpx --disable-wtmp --disable-wtmpx
  make -j"$jobs" PROGRAMS=dropbear STATIC=1 dropbear
)

"${cross_prefix}strip" "$source_tree/dropbear"
"$llvm_readelf" -l "$source_tree/dropbear" \
  >"$source_tree/program-headers.txt"
grep -E -q "LOAD +0x[0-9a-f]+ +${address/0x/0x0*}" "$source_tree/program-headers.txt"

if [[ -e "$output" ]]; then mv -T -- "$output" "$previous"; fi
mv -T -- "$source_tree" "$output"
