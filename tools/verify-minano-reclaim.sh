#!/bin/sh
# Run with an installed native mi-nano sysroot, not the host libc.
set -eu
prefix=${1:?usage: verify-minano-reclaim.sh installed-prefix}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cc="$prefix/bin/musl-clang"
if [ ! -x "$cc" ]; then cc="$prefix/bin/musl-gcc"; fi
test -x "$cc"
for mode in static dynamic; do
	flags=
	if [ "$mode" = static ]; then flags=-static; fi
	"$cc" -O2 -fno-builtin -pthread -Wl,--eh-frame-hdr $flags \
		"$here/tests/minano-reclaim.c" -o "$tmp/$mode"
	if [ "$mode" = static ]; then
		timeout 90 "$tmp/$mode"
	else
		timeout 90 "$prefix/lib/libc.so" "$tmp/$mode"
	fi
done
"$cc" -O2 -fno-builtin -pthread -Wl,--eh-frame-hdr -static \
	"$here/tests/minano-reclaim-namespace.c" -o "$tmp/namespace"
timeout 90 "$tmp/namespace"
