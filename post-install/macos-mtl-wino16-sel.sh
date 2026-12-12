#!/bin/bash
# MTL driver: keep the fused Winograd fp32 kernel, but take the fp16 fused variants out of it.
# The selector for the MPSIntel fused Winograd (0x59668, jump table at 0x597f4, variants 0x20..0x26) picks
# fused_winograd_conv_6x3_fp16 (variant 2) and _fp16_anyneuron (variant 3) for half-precision convolutions.
# On TGL/ADL these give wrong results: the fp16 kernel declares 8 KB of SLM but needs more (random whole 6x6 tiles
# wrong), _fp16_anyneuron relies on patch token 38 (private memory), which the driver ignores, so the neuron is
# never applied, and even with the SLM fixed the half-accumulated F(6x6,3x3) is too imprecise for Vision's OCR
# (VNRecognizeTextRequest returns no lines). Here both entries point to the selector's "not supported" exit (0x596be,
# al=1): the plugin keeps the fp32 fused kernel and uses conv_fp16_opt / conv_optimized for the fp16 layers.
# Same offsets in 0.4.4 and 0.4.6. Test: g15/test/xe-mpsconv16.mm.
#   sudo bash macos-mtl-wino16-sel.sh           apply
#   sudo bash macos-mtl-wino16-sel.sh remove    original entries back
#   bash macos-mtl-wino16-sel.sh estado
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
B=/Library/GPUBundles/AppleIntelTGLGraphicsMTLDriver.bundle
BIN=$B/Contents/MacOS/AppleIntelTGLGraphicsMTLDriver
O=$((0x597fc))   # entries 2 and 3 of the table at 0x597f4
rd() { od -An -tx1 -j "$2" -N"$3" "$1" | tr -d " \n"; }
ORIG=02ffffff33ffffff; NOVO=cafeffffcafeffff   # 0x596f6/0x59727 - 0x597f4  ->  0x596be - 0x597f4
st() { case "$(rd "$BIN" $O 8)" in $ORIG) echo original;; $NOVO) echo aplicado;; *) echo desconhecido;; esac; }
put() { T="$BIN.novo"; cp -p "$BIN" "$T"; echo "$1" | xxd -r -p | dd of="$T" bs=1 seek=$O conv=notrunc 2>/dev/null
  codesign -f -s - "$T" >/dev/null 2>&1; mv -f "$T" "$BIN"; codesign -f -s - "$B" >/dev/null 2>&1 || true; }
[ -f "$BIN" ] || { echo "nao achei $BIN"; exit 1; }
case "${1:-aplicar}" in
 estado) echo "WINO16: $(st)";;
 aplicar) [ "$(id -u)" = 0 ] || { echo "rode com sudo"; exit 1; }
   case "$(st)" in aplicado) echo "WINO16: ja aplicado";; original) put $NOVO; echo "WINO16: $(st) (fp16 fora do fundido)";;
     *) echo "bytes inesperados em 0x597fc: driver diferente, nada feito"; exit 1;; esac;;
 remove) [ "$(id -u)" = 0 ] || { echo "rode com sudo"; exit 1; }
   [ "$(st)" = aplicado ] || { echo "WINO16: $(st)"; exit 1; }; put $ORIG; echo "WINO16: $(st)";;
 *) sed -n 2,14p "$0"; exit 1;;
esac
