#!/bin/bash
# MTL driver: Wa_1607854226 for compute (TGL/ADL/RPL). The compute preamble (COCLGen8CommandTransport) emits
# STATE_BASE_ADDRESS while in GPGPU mode; on these parts non-pipelined state is not applied in GPGPU mode. Like Mesa:
# program SBA in 3D mode, then switch back to GPGPU.
#   1. preamble template (ResetPreambleCmds 0x3789f, InitializeCmdTransport 0x37959): PIPELINE_SELECT GPGPU 0x69041302
#      -> 3D 0x69041310 (1 byte each: 0x378a5, 0x3795f);
#   2. BuildPreambleCmds: after the SBA (0x38e0f) the debug block (computeSSKernelDebugEnable, always 0) becomes our
#      code: je at 0x38e26 -> nop, and at 0x38e28 PIPE_CONTROL (DC + RT flush + CS stall, 6 DW) + PIPELINE_SELECT GPGPU
#      (28 bytes; BuildGen8CommandBuffer 0x38ac6 guarantees >= 4 KB free first).
# The __text is identical in 0.4.4 and 0.4.6.
#   sudo bash macos-mtl-sba3d.sh           apply
#   sudo bash macos-mtl-sba3d.sh remove    original bytes back
#   bash macos-mtl-sba3d.sh estado
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
B=/Library/GPUBundles/AppleIntelTGLGraphicsMTLDriver.bundle
BIN=$B/Contents/MacOS/AppleIntelTGLGraphicsMTLDriver
NEW="498b8424c8000000488b484848ba0400007aa010100048891131d24889510848895110c7411802130469488340481ce93c000000"
OLD="498b8424c8000000488b48488b1566292500895108488b1554292500488911b90c00000048014848498b8424c8000000488b5048"
rd() { od -An -tx1 -j "$2" -N"$3" "$1" | tr -d " \n"; }
st() { local a b j c; a=$(rd "$BIN" $((0x378a5)) 1); b=$(rd "$BIN" $((0x3795f)) 1); j=$(rd "$BIN" $((0x38e26)) 2)
  c=$(rd "$BIN" $((0x38e28)) $(( ${#NEW}/2 )))
  if [ "$a$b$j" = 02027470 ] && [ "$c" = "$OLD" ]; then echo original
  elif [ "$a$b$j" = 10109090 ] && [ "$c" = "$NEW" ]; then echo aplicado; else echo desconhecido; fi; }
w() { printf "$(echo "$3" | sed 's/../\\x&/g')" | dd of="$1" bs=1 seek=$(($2)) conv=notrunc 2>/dev/null; }
put() { T="$BIN.novo"; cp -p "$BIN" "$T"; w "$T" 0x378a5 "$1"; w "$T" 0x3795f "$1"; w "$T" 0x38e26 "$2"; w "$T" 0x38e28 "$3"
  codesign -f -s - "$T" >/dev/null 2>&1; mv -f "$T" "$BIN"; codesign -f -s - "$B" >/dev/null 2>&1 || true; }
[ -f "$BIN" ] || { echo "nao achei $BIN"; exit 1; }
case "${1:-aplicar}" in
 estado) echo "SBA3D: $(st)";;
 aplicar) [ "$(id -u)" = 0 ] || { echo "rode com sudo"; exit 1; }
   case "$(st)" in aplicado) echo "SBA3D: ja aplicado";; original) put 10 9090 "$NEW"; echo "SBA3D: $(st)";;
     *) echo "bytes inesperados: driver diferente, nada feito"; exit 1;; esac;;
 remove) [ "$(id -u)" = 0 ] || { echo "rode com sudo"; exit 1; }
   [ "$(st)" = aplicado ] || { echo "SBA3D: $(st)"; exit 1; }; put 02 7470 "$OLD"; echo "SBA3D: $(st)";;
 *) sed -n 2,13p "$0"; exit 1;;
esac
