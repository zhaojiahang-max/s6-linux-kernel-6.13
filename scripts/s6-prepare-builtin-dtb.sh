#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
src="$root/arch/arm64/kernel/s6_builtin.dts"
dst="$root/arch/arm64/kernel/s6_builtin.dtb"
command -v dtc >/dev/null 2>&1 || { echo 'Install device-tree-compiler (dtc) first.' >&2; exit 1; }
tmp=$(mktemp "$dst.XXXXXX")
trap 'rm -f "$tmp"' EXIT HUP INT TERM
dtc -I dts -O dtb -o "$tmp" "$src"
mv "$tmp" "$dst"
trap - EXIT HUP INT TERM
printf 'Prepared %s\n' "$dst"
