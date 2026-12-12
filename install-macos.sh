#!/bin/bash
# Post-install for the Dell G15 5530 EFI, run once in macOS after the first boot with WhateverXe Graphics installed.
#   sudo bash install-macos.sh check     only reports what is installed (changes nothing)
#   sudo bash install-macos.sh install   applies everything below, then asks you to reboot
# Steps (each one is also a script you can run alone; backups of every patched file go to /Library/G15-uhd):
#   1. Metal leak check              nothing to apply since Graphics 0.4.4 (WhateverXe#47)
#   2. VA driver patches             post-install/macos-patch-wex-va.sh
#   3. Metal stencil shim            prebuilt/stencilfix/instalar.sh
#   4. Metal compute patches         post-install/macos-mtl-btprefetch.sh, macos-mtl-sba3d.sh, macos-mtl-wino16-sel.sh
#                                    (each one: 'remove' puts the original bytes back)
#   5. Audio HAL plug-in XeSpeakers  prebuilt/audio/install.sh
#   6. G15.app (as your user)        prebuilt/G15.app-installer/install.sh
#   7. pmset sleep settings          battery: display 3 min, sleep 5 min; AC: display 5 min, sleep 15 min
# Not done here: NullMoth 3.2 (use its own installer, see README).
set -uo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
H=$(cd "$(dirname "$0")" && pwd)
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
U=${SUDO_USER:-}; [ -n "$U" ] && [ "$U" != root ] || { echo "run with sudo from your own user account (not as root)"; exit 1; }
MTL=/Library/GPUBundles/AppleIntelTGLGraphicsMTLDriver.bundle/Contents/MacOS
VA=/Library/GPUBundles/AppleIntelTGLGraphicsVADriver.bundle/Contents/MacOS/AppleIntelTGLGraphicsVADriver

gfx() { pkgutil --pkg-info org.b00t0x.WhateverXe.Tahoe 2>/dev/null | awk '/^version/{print $2}'; }
mtl_state() {   # 0x7ed7b: leak fix of Graphics 0.4.4 and 0.4.6 (jmp) / old 2-byte patch at 0x7ed87 / original
  case "$(xxd -s $((0x7ed7b)) -l 14 -p "$MTL/AppleIntelTGLGraphicsMTLDriver" 2>/dev/null)" in
    e98032f8ff9090909090909090*) echo "fixed in the package (ok)";; 488b0526b1410041803c06009090) echo "OLD 2-byte patch: reinstall WhateverXe Graphics 0.4.6";;
    488b0526b1410041803c0600750d) echo "leaks (Graphics 0.4.0/0.4.1): install 0.4.6";; *) echo "unknown";; esac
}
mtlc_state() { local f; for f in btprefetch sba3d wino16-sel; do bash "$H/post-install/macos-mtl-$f.sh" estado 2>/dev/null | tr '\n' ' '; done; }
va_state() { bash "$H/post-install/macos-patch-wex-va.sh" check 2>/dev/null | sed 's/; original backup.*//' || echo "no VA driver"; }
check() {
  local K; K=$(kmutil showloaded 2>/dev/null)
  loaded() { printf '%s\n' "$K" | grep -c "$1" >/dev/null && echo loaded || echo "NOT loaded"; }
  echo "macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion))"
  echo "WhateverXe Graphics: $(gfx || true)  (tested: 0.4.6; WhateverXe 0.8.7 needs 0.4.6)"
  echo "WhateverXe kext:     $(printf '%s\n' "$K" | awk '/org.b00t0x.WhateverXe /{print $7; exit}' | tr -d '()')"
  echo "1. Metal leak:       $(mtl_state)"
  echo "2. VA driver:        $(va_state)"
  echo "3. stencil shim:     $([ -f "$MTL/impostor-real.dylib" ] && echo installed || echo "not installed")"
  echo "4. Metal compute:    $(mtlc_state)(aplicado = applied)"
  echo "5. XeSpeakers:       $([ -d /Library/Audio/Plug-Ins/HAL/XeSpeakers.driver ] && echo installed || echo "not installed"); AudShim kext $(loaded AudShim)"
  echo "6. G15.app:          $([ -d "$(eval echo ~$U)/Applications/G15.app" ] && echo installed || echo "not installed"); G15Fan kext $(loaded G15Fan)"
  echo "7. pmset:            $(pmset -g custom | awk '/Battery Power/{b=1} /AC Power/{b=0} $1=="sleep"{printf "%s sleep %s  ", (b?"battery":"AC"), $2}')"
  echo "   NullMoth:         $(printf '%s\n' "$K" | awk '/com.nullmoth.NVRM /{print $7; exit}' | tr -d '()')"
}

case "${1:-check}" in
  check) check;;
  install)
    v=$(gfx || true)
    [ -n "$v" ] || { echo "install the WhateverXe Graphics package (0.4.6) first, then reboot and run this again"; exit 1; }
    [ "$v" = 0.4.6 ] || echo "WARNING: WhateverXe Graphics $v is installed; this kit is tested with 0.4.6 (WhateverXe 0.8.7 needs it). Each patch checks its bytes and stops if they differ."
    echo "== 1. Metal leak: $(mtl_state)"
    echo "== 2. VA driver patches"; bash "$H/post-install/macos-patch-wex-va.sh" || echo "   (step 2 failed)"
    echo "== 3. Metal stencil shim"; bash "$H/prebuilt/stencilfix/instalar.sh" || echo "   (step 3 failed)"
    echo "== 4. Metal compute patches (binding-table prefetch, compute SBA in 3D mode, fp16 fused Winograd off)"
    for f in btprefetch sba3d wino16-sel; do bash "$H/post-install/macos-mtl-$f.sh" aplicar || echo "   (step 4 failed: $f)"; done
    echo "== 5. Audio plug-in";       bash "$H/prebuilt/audio/install.sh" || echo "   (step 5 failed)"
    echo "== 6. G15.app";             sudo -u "$U" bash "$H/prebuilt/G15.app-installer/install.sh" || echo "   (step 6 failed)"
    echo "== 7. pmset"
    pmset -b displaysleep 3 sleep 5 && pmset -c displaysleep 5 sleep 15 && pmset -a hibernatemode 0 standby 0 && echo "   done"
    echo; check
    echo; echo "Now REBOOT. Then install NullMoth 3.2 with its own installer (README)."
    echo "Reinstalling WhateverXe Graphics undoes steps 2-4: run this script again afterwards.";;
  *) echo "usage: sudo bash install-macos.sh check | install"; exit 1;;
esac
