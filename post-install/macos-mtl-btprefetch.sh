#!/bin/bash
# MTL driver: binding-table prefetch count = 0 in the compute INTERFACE_DESCRIPTOR (WhateverXe #239, cause 2).
# PatchIDData builds DW4 with 'movabsq $0xffffffff001f,%r11' (49 bb 1f 00 ff ff ff ff 00 00): bits 4:0 = 31 entries for
# every kernel (InitializeDSH computes (count - 1) & 0x1F with a count the normal decode path leaves at 0). Entries past
# the real ones are leftovers from earlier kernels; the hardware prefetches them and faults (CAT_ERROR in GPGPU_WALKER)
# on pages already freed. Mesa programs the real count. Here: 1f -> 00 (no prefetch). Same offset in 0.4.4 and 0.4.6.
#   sudo bash macos-mtl-btprefetch.sh           apply
#   sudo bash macos-mtl-btprefetch.sh remove    original byte back
#   bash macos-mtl-btprefetch.sh estado
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
B=/Library/GPUBundles/AppleIntelTGLGraphicsMTLDriver.bundle
BIN=$B/Contents/MacOS/AppleIntelTGLGraphicsMTLDriver
O=$((0x39048))
rd() { od -An -tx1 -j "$2" -N"$3" "$1" | tr -d " \n"; }
st() { case "$(rd "$BIN" $O 10)" in 49bb1f00ffffffff0000) echo original;; 49bb0000ffffffff0000) echo aplicado;; *) echo desconhecido;; esac; }
put() { T="$BIN.novo"; cp -p "$BIN" "$T"; printf "\\x$1" | dd of="$T" bs=1 seek=$((O+2)) conv=notrunc 2>/dev/null
  codesign -f -s - "$T" >/dev/null 2>&1; mv -f "$T" "$BIN"; codesign -f -s - "$B" >/dev/null 2>&1 || true; }
[ -f "$BIN" ] || { echo "nao achei $BIN"; exit 1; }
case "${1:-aplicar}" in
 estado) echo "BTPREFETCH: $(st)";;
 aplicar) [ "$(id -u)" = 0 ] || { echo "rode com sudo"; exit 1; }
   case "$(st)" in aplicado) echo "BTPREFETCH: ja aplicado";; original) put 00; echo "BTPREFETCH: $(st) (0 entradas)";;
     *) echo "bytes inesperados em 0x39048: driver diferente, nada feito"; exit 1;; esac;;
 remove) [ "$(id -u)" = 0 ] || { echo "rode com sudo"; exit 1; }
   [ "$(st)" = aplicado ] || { echo "BTPREFETCH: $(st)"; exit 1; }; put 1f; echo "BTPREFETCH: $(st)";;
 *) sed -n 2,9p "$0"; exit 1;;
esac
