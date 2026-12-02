#!/usr/bin/env bash
# Builds the zone kernel the way Edera ships it, less debug info.
#
# Every zone boots the zone kernel. Its config is a fragment against the
# architecture's defconfig, kept in edera-dev/linux-kernel-oci. This merges
# the fragment from the tip of that repository's main branch over defconfig,
# as linux-kernel-oci does, and builds the boot image and the modules it
# publishes. A change that breaks the shipped zone kernel fails here, and not
# in the next image build.
#
# BTF and DWARF debug info are left out. They are most of the cost of a
# build, and not what a change to the sources breaks.
#
# Usage:
#   zone-build.sh <x86_64|arm64> <objdir> [jobs]
#
# Run from the top of a kernel tree. <objdir> is created if missing and may be
# reused between runs. For arm64 it uses CROSS_COMPILE (default
# aarch64-linux-gnu-) unless LLVM is set, in which case it builds with clang.
#
# Exit status: make's on a build failure; git's if the zone config cannot be
# fetched.

set -euo pipefail

if [ $# -lt 2 ] || [ $# -gt 3 ]; then
	echo "usage: $0 <x86_64|arm64> <objdir> [jobs]" >&2
	exit 2
fi
arch=$1
objdir=$2
jobs=${3:-$(nproc)}

# linux-kernel-oci keeps its configs in a directory named for the machine
# architecture, and publishes the image that architecture boots from.
case $arch in
x86_64)
	karch=x86
	ocidir=x86_64
	image=bzImage
	# make reads LLVM from the environment; x86 is always the gcc build.
	unset LLVM
	cross=()
	;;
arm64)
	karch=arm64
	ocidir=aarch64
	image=Image.gz
	if [ -n "${LLVM:-}" ]; then
		cross=(LLVM=1)
	else
		cross=(CROSS_COMPILE="${CROSS_COMPILE:-aarch64-linux-gnu-}")
	fi
	;;
*)
	echo "unknown arch: $arch" >&2
	exit 2
	;;
esac

mkdir -p "$objdir"
mk() { make -s ARCH="$karch" "${cross[@]}" O="$objdir" "$@"; }

mk defconfig

oci=https://github.com/edera-dev/linux-kernel-oci
cfgrepo=$(mktemp -d)
trap 'rm -rf "$cfgrepo"' EXIT
git init -q --bare "$cfgrepo"
git -C "$cfgrepo" fetch -q --depth 1 "$oci" main
git -C "$cfgrepo" show "FETCH_HEAD:configs/$ocidir/zone.config" >"$cfgrepo/zone.config"
echo "zone-build: merging zone.config from $oci@$(git -C "$cfgrepo" rev-parse FETCH_HEAD)"
scripts/kconfig/merge_config.sh -m -O "$objdir" "$objdir/.config" "$cfgrepo/zone.config" >/dev/null

scripts/config --file "$objdir/.config" \
	--enable DEBUG_INFO_NONE \
	--disable DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT \
	--disable DEBUG_INFO_BTF --disable DEBUG_INFO_BTF_MODULES
mk olddefconfig

mk -j"$jobs" "$image" modules
echo "zone-build: $arch $image and modules built in $objdir"
