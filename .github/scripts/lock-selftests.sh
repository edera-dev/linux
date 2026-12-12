#!/usr/bin/env bash
# Runs the file lock selftests on the kernel tree in the current directory:
# v9fs against its own 9P server (filesystems/9p), FUSE against a raw
# /dev/fuse server (filesystems/fuse, including Edera's
# FUSE_EDERA_LOCK_RETRY), and the OFD lock test (filelock).
#
# It builds a small x86_64 kernel for QEMU with virtme-ng, builds the tests
# against that kernel's headers, and runs them as root in the guest, which
# sees the host's filesystem read-only, with a writable overlay on /tmp.
# Every test runs even if an earlier one fails.
#
# Usage:
#   lock-selftests.sh <objdir>
#
# <objdir> holds the kernel build and the test binaries. VNG names the
# virtme-ng command (default vng); the host needs qemu-system-x86_64 and, for
# speed, /dev/kvm.
#
# Exit status: 0 if every test passed, 1 if one failed, or the status of the
# build step that failed.

set -euo pipefail

if [ $# -ne 1 ]; then
	echo "usage: $0 <objdir>" >&2
	exit 2
fi
mkdir -p "$1"
objdir=$(realpath "$1")
vng=${VNG:-vng}
out=$objdir/selftests
st=tools/testing/selftests

frag=$objdir/lock-selftests.config
{
	cat "$st/filesystems/9p/config"
	echo CONFIG_FUSE_FS=y
} >"$frag"

"$vng" --build --config "$frag" O="$objdir"
make -s O="$objdir" headers
khdr="-isystem $objdir/usr/include"

mkdir -p "$out/9p" "$out/fuse" "$out/filelock"
make -s -C "$st/filesystems/9p" OUTPUT="$out/9p" KHDR_INCLUDES="$khdr"
make -s -C "$st/filesystems/fuse" OUTPUT="$out/fuse" KHDR_INCLUDES="$khdr" \
	"$out/fuse/fuse_lock_test" "$out/fuse/fuse_edera_lock_retry_test"
make -s -C "$st/filelock" OUTPUT="$out/filelock" KHDR_INCLUDES="$khdr"

tests="9p/lock_test fuse/fuse_lock_test fuse/fuse_edera_lock_retry_test filelock/ofdlocks"
run="cd '$out' && rc=0 && for t in $tests; do echo \"# === \$t\"; ./\$t || rc=1; done; exit \$rc"
"$vng" --user root --cpus 4 --memory 2G --exec "$run" O="$objdir"
