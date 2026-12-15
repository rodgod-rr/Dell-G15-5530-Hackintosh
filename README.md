# Dell G15 5530 Hackintosh: macOS Tahoe 26.7.3, OpenCore EFI

The EFI I use every day on my Dell G15 5530, with what works, what partly works and what does not.
**It is a snapshot of a working setup, not a polished guide.** Read the whole page before trying it. Your BIOS, SSD
and panel may differ, and the DSDT here was dumped from my machine. What changed and why: [CHANGELOG](CHANGELOG.md).

| | |
|---|---|
| CPU | Intel Core i5-13450HX (Raptor Lake-HX, 6P + 4E) |
| iGPU | Intel UHD Graphics 8086:A78B (16 EU), drives the internal panel |
| dGPU | NVIDIA RTX 4050 Laptop 10de:28e1 (HDMI is wired to it) |
| Panel | 1920x1080 120 Hz eDP |
| Wi-Fi / BT | Intel AX211 (CNVi) |
| Ethernet | Realtek RTL8111 |
| Touchpad | Synaptics I2C HID 06CB:CE81 |
| SSD | Samsung 970 EVO (macOS); Windows on a second NVMe |
| BIOS | 1.0 (2026-01-21), shown in macOS as firmware 2094.80.5.0.0 |
| macOS | Tahoe 26.7.3 (25G342) |
| OpenCore | 1.0.8, SMBIOS MacBookPro16,1 |

## What works

- **Intel UHD graphics with acceleration:** Metal 2, QE/CI, 8 GB shared VRAM (`wexg15unimem=8191`; Metal sees 7 GB), internal panel at 120 Hz, brightness
  keys and slider, Night Shift.
  - Uses [WhateverXe](https://github.com/b00t0x/WhateverXe) through my fork
    [rodgod-rr/WhateverXe `modo3-oficial-090`](https://github.com/rodgod-rr/WhateverXe/tree/modo3-oficial-090)
    (WhateverXe 0.9.0 plus the G15 changes), with the [WhateverXe Graphics](https://github.com/b00t0x/WhateverXe-Graphics) **0.4.6**
    package and three Metal compute patches from the post-install (from my
    [Graphics fork, branch `g15`](https://github.com/rodgod-rr/WhateverXe-Graphics/tree/g15/g15)).
  - **GuC 70 firmware scheduling ([XeGuC](https://github.com/rodgod-rr/XeGuC), on by default).** Apple's driver was
    built for a pre-production GuC; XeGuC makes it run Intel's current GuC 70 firmware (`tgl_guc_70.bin` from
    linux-firmware), which then also handles the GPU clock (SLPC, 300-1450 MHz), as on Linux and Windows. Since
    2026-12-15 this EFI runs XeGuC 0.2.0-beta with Apple's own GuC scheduler ("scheduler 3", `IGGuC`, `-xeguc-modo3`),
    Apple's context priorities mapped to the GuC (`-xeguc-prio`: WindowServer stays fluid under compute) and RC6 left
    to the framebuffer as on a Mac (`-xeguc-nogucrc`); see the section on scheduler 3 below. Under the GPU-hang reproducer of
    [WhateverXe#239](https://github.com/b00t0x/WhateverXe/issues/239) (Finder Gallery + Quick Look for 30 min) the host
    scheduler hung within 14 s to about 20 min; with GuC 70 + SLPC + GuC RC6, 4 runs of 30 min had no hang, and one render-engine fault
    was recovered by the GuC in 217 ms with the desktop still running. One machine, few runs: details in
    [WhateverXe#294](https://github.com/b00t0x/WhateverXe/issues/294). `-disablegfxfirmware` goes back to the host
    scheduler (XeGuC then stays off).
  - **Compute engine off (`-wex-g15-noccs`).** Apple's driver turns on the compute engine (CCS) alongside the render
    engine, which Intel's TGL PRM Vol 14 forbids ("Dual Context - Invalidate hang"); Live Text, `mediaanalysisd` and
    `photoanalysisd` hung the GPU. Compute runs on the render engine instead, as on Linux. XeGuC never uses the CCS.
  - **Panel Self Refresh (`wexg15psr=3`):** with a still screen the package drops from about 2.4 W to 1.5 W.
    `sudo sysctl debug.g15psr=0` turns it off.
- **RTX 4050 for Metal/compute** through [NullMoth](https://github.com/nullmoth/nvidia-macos-driver) **3.3**, alongside
  the UHD: Metal 3, about 4.9 TFLOPS.
  - **As an external GPU (`-g15egpu`):** apps with "Prefer External GPU" in Finder > Get Info run on the RTX; everything
    else stays on the UHD. NullMoth's default app list (`*`) is fine with it.
  - `-g15fbsrwc`: stopping the RTX took 3.6-5.3 s (NullMoth cleared its 75 MB VRAM save area through an uncached
    mapping); `G15PM` maps it write-combined and the stop takes about 0.5 s.
  - Optional, not in this EFI: the `g15-intel-32` branch of my
    [NullMoth fork](https://github.com/rodgod-rr/nvidia-macos-driver) replaces NullMoth's Metal plugin so that listing
    the GPUs no longer wakes the RTX (only real use does), and NVIDIA's video decoder (NVDEC) is used only when an app
    asks for it.
- **RTX powered off when idle.** NullMoth's own RTD3 cannot cut power on this laptop
  ([nullmoth#428](https://github.com/nullmoth/nvidia-macos-driver/issues/428)). Two ways that work here:
  - **With stock NullMoth (this EFI):** G15.app's "RTX ( Desligada | Ligada | Automática )" selector. Auto turns it off
    after 30 s idle on battery or 5 min on AC: `G15Fan` suspends it through NullMoth's sleep code and cuts power
    (`PG01._OFF`, boot-arg `-g15fan-rtxpm-corte`); `G15PM` turns it back on (about 1.2 s) when an app makes its first
    real GPU call. G15.app's "App na RTX" card can pause a background app that keeps the RTX busy.
  - **With NVIDIA's own GC6 (what I use, needs my NVRM build, not included):** an NVRM built from the `g15-gc6-32`
    branch of my [NullMoth fork](https://github.com/rodgod-rr/nvidia-macos-driver) lets NVIDIA's resource manager decide
    and do the whole transition (GC6 with VRAM kept, then power cut); any GPU use brings it back in about 1.2 s with no
    desktop stutter. Boot-args, only with that NVRM: `nvrmdynpm=2 nvrmnvpcf=1
    nvregdwords=DynamicPowerManagement=3;DynamicPowerManagementVideoMemoryThreshold=0;PCIEPowerControl_8086a7190bf81028=39`.
  - **On battery with the RTX off:** about 1.2-1.7 W of CPU package with the screen on and 1.5-1.7 W with it off.
  - A Logitech Lightspeed USB receiver (`046d:c539`) adds about 2 W: it polls at a fixed 1000 Hz and never lets USB
    idle (Windows shows the same). On battery, use the mouse over Bluetooth if it has it.
- **Sleep (Deep Idle / S0; the firmware has no S3).** Sleep and wake work every time; overnight on battery the package
  stays in PC10, about 1 W (~2 %/h).
  - Wakes from the lid, internal keyboard, touchpad, power button and USB.
  - Needs my WhateverXe fork, `SSDT-DeepIdle` and `SSDT-LIDWAKE`; the RTX is powered off during sleep by `G15Fan` +
    `SSDT-RTXKEXT`.
  - Display sleep without system sleep works too.
- **Video:** H.264 and HEVC hardware decode, H.264 hardware encode, Live Text / Vision text recognition on the UHD, the
  Apple TV app, App Store videos and video screen savers. The VA driver needs the post-install patches.
  - **VP9 hardware decode** (YouTube up to 4K in Safari and Chrome) is a separate, optional project:
    [XeVP9](https://github.com/rodgod-rr/XeVP9). It is not in this kit; I run it with AMFI on (see
    [AMFI and your own keys](#amfi-and-your-own-signing-keys)).
  - Apple Music with FairPlay also works on my machine, but it needs Apple's Tiger Lake VAME bundle, which is not
    included here.
- **Audio** (`AudShim` + the `XeSpeakers` HAL plug-in): internal speakers with volume and mute, internal microphone
  with DeepFilterNet3 noise suppression, and the headphone jack with automatic switching and headset microphone.
- **Connectivity:** Wi-Fi (AirportItlwm), Bluetooth, Ethernet (RTL8111), USB, iMessage and FaceTime.
  - **Bluetooth on without the extra 5 W:** the Bluetooth controller never suspended on macOS (about 7.6 W of package
    with Bluetooth on). The kexts here come from my
    [IntelBluetoothFirmware fork](https://github.com/rodgod-rr/IntelBluetoothFirmware/tree/usb-idle) (2.5.3 plus USB
    idle; also sent upstream), which lets the controller suspend after 2 s idle (`ibtidle=ms` changes it): about
    1.8-2.0 W with Bluetooth on, mouse over Bluetooth working.
  - `G15PM` does the same for the webcam and the keyboard-light controller (`sudo sysctl debug.g15usbidle=0` turns it
    off).
- **Input:** keyboard (VoodooPS2), touchpad (VoodooI2C, GPIO interrupt mode), and the Fn keys F5 / F9 / F10 through
  G15.app.
- **Keyboard lighting** (G15.app → "Luz do teclado…"): one color or 4 zones, the controller's effects (static,
  breathing, morph, spectrum, wave), brightness, presets and your own profiles, and the BIOS "turn off after" timeout.
  Nothing is written to the controller's flash; G15.app applies your choice at login and on wake.
- **Power and thermals:** battery status and charging; HWP with full turbo, C8/C10 and EPP per profile (`G15PM`); fans
  and thermal profiles (Battery, Quiet, Balanced, Performance, G-Mode) through Dell WMAX (`G15Fan`); CPU/RTX
  temperatures in the menu bar (G15.app).
- **P-cores and E-cores** through [IntelHybridCores](https://github.com/rodgod-rr/IntelHybridCores) 0.5.1: background
  work runs on the E-cores and the foreground on the P-cores. `hcmode=4` keeps background work on the E-cores only
  (about half the package power under heavy background load); `hcmode=2` makes it a preference; `hcpower=4,2` switches
  between them on battery and AC. Activity Monitor shows Performance and Efficiency cores; System Information shows 10
  cores, 16 threads. CpuTopologyRebuild is not used.
  - **Package power limit (`hcpl1=55,157`):** the BIOS caps the long-term limit (PL1) at 55 W and leaves the real one
    to Dell's Windows software; this sets 55 W on battery and 157 W on AC, as on Windows. More heat under sustained
    load: remove it or use a lower AC value if you prefer it cooler.
- **Dual boot with Windows** on a separate NVMe, chosen from the Dell F12 menu.

## What partly works

- **HDMI (wired to the RTX):** a cable connected at boot works (extended and mirrored, resolution changes, unplug and
  replug). After a boot without a cable, NullMoth 3.2 sees a new cable
  ([nullmoth#288](https://github.com/nullmoth/nvidia-macos-driver/issues/288)), but the picture only shows up after a
  WindowServer restart (`sudo killall -9 WindowServer`, which logs you out). The RTX must be on: with the selector,
  pick "Ligada" before connecting.
- **Boot logo:** the Apple logo is drawn a few times in a row when the UHD takes over from the firmware
  ([WhateverXe#131](https://github.com/b00t0x/WhateverXe/issues/131)).
- **Camera/microphone permissions:** with AMFI relaxed, macOS does not show its permission prompt to third-party apps.
  G15.app shows its own prompt and writes the permission. With AMFI on, macOS's own prompt comes back.

## What does not work

- **FairPlay video** (Prime Video app, Apple TV+ and protected video in Safari, error -15842). Apple's key server
  needs a Mac with a T2/Apple silicon identity; there is no local fix. Protected video plays in **Chrome** (Widevine),
  but on my machine only with AMFI on (see below).
- **AV1 hardware decode**, and 10-bit VP9.
- **Hibernation** (not set up, `hibernatemode 0`).
- **Not tested:** HDMI audio, FileVault, Sidecar, AirDrop and Handoff. (The G15 5530 has no card reader and no video
  output on USB-C.)

## AMFI and your own signing keys

This EFI runs with AMFI relaxed (`amfi_get_out_of_my_way=1` + `AMFIPass-Mod`) and SIP partly off
(`csr-active-config` 0x0A43), because the post-install re-signs the patched GPU bundles ad hoc. That is enough for
everything in "What works", but it lowers your security, and some things need AMFI on:

- **Protected video in Chrome** (Widevine: Prime Video, Netflix and others): played with AMFI on, did not play with AMFI
  relaxed (one test; Safari's FairPlay video does not work either way, see above).
- **VP9 by hardware ([XeVP9](https://github.com/rodgod-rr/XeVP9))**: tested only with AMFI on.
- **macOS's own camera/microphone prompt** for third-party apps.

To run with AMFI on, every file that was patched or re-signed must be signed by a certificate authority that AMFI
trusts, and that has to be **your own**. I do not ship my keys and you should not use anyone else's:

1. Create your own root CA, intermediate and code-signing certificate, as described in
   [AMFIAnchor's signing guide](https://github.com/b00t0x/AMFIAnchor/blob/main/Docs/Signing.md). Keep the private keys
   off the EFI and out of any repository.
2. Add [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor) (Lilu plugin) and an anchor kext with **your** root CA (a kext
   with only an Info.plist, as in AMFIAnchor's docs) to `EFI/OC/Kexts` and `config.plist`, right after Lilu.
3. Sign with your identity everything that is not Apple-signed anymore: the patched VA and Metal drivers and the
   stencil shim in `/Library/GPUBundles`, XeVP9's library if you use it, NullMoth's kexts and Metal plugin
   (`NVMTLDriver`, `libvulkan*`), then rebuild the auxiliary kext collection (`kmutil`). Re-sign again after every
   reinstall or update of those components.
4. Boot once with AMFI still relaxed and check that AMFIAnchor loaded your anchor
   (`ioreg -r -c AMFIAnchor -l`: `InstallStatus 1`, your anchor counted, none rejected).
5. Remove `amfi_get_out_of_my_way=1` from the boot-args. Keep a way back: a USB stick with this EFI as it is.

A missed file shows up as a process killed with "Code Signature Invalid" (for example WindowServer in a loop, black
screen at boot): boot from the stick and sign it.

## Will it work on my G15?

| Your machine | Expected |
|---|---|
| G15 5530, i5-13450HX, RTX 4050, FHD 120 Hz, BIOS 1.0 | Same as mine (this is the tested machine) |
| Other BIOS version | Probably boots, but `DSDT.aml` is from BIOS 1.0: rebuild it from your own dump (step 4 below) |
| i7-13650HX / i9-13900HX (other UHD device ID) | **Untested.** The WhateverXe fork's RPL-S fix is gated on A78B; another user with a 13650HX had no acceleration ([WhateverXe#51](https://github.com/b00t0x/WhateverXe/issues/51)) |
| RTX 4060 | Untested; NullMoth supports it in general |
| 165 Hz or QHD panel | Untested |
| G15 5535 (AMD) / 5520 / 5511 | **No.** Different platform |

The touchpad wake uses a hard-coded GPIO pad (GPP_E3); with other touchpad wiring it will not wake (everything else
still works).

## BIOS settings

- Secure Boot **off**.
- Storage in **AHCI** (no RAID/VMD).
- **Hybrid Graphics ON** (Video > Enable Hybrid Graphics / Advanced Optimus), so the internal panel stays on the UHD.

## Install from scratch

1. **Make the USB installer.** Download macOS Tahoe recovery with `macrecovery.py` from the
   [OpenCorePkg](https://github.com/acidanthera/OpenCorePkg/releases) `Utilities` folder (or make a full installer on a
   real Mac), format the stick as FAT32 / GPT ([Dortania guide](https://dortania.github.io/OpenCore-Install-Guide/installer-guide/))
   and copy this `EFI` folder to it.
2. **Use the installer config.** On the stick, rename `EFI/OC/config.plist` to `config-system.plist` and
   `EFI/OC/config-install.plist` to `config.plist`. It boots without iGPU acceleration (WhateverGreen with `-wegnoegpu`,
   no WhateverXe) and with the touchpad in polling mode.
3. **SMBIOS.** Generate a `MacBookPro16,1` serial with [GenSMBIOS](https://github.com/corpnewt/GenSMBIOS) and put the
   **same** `SystemSerialNumber`, `MLB`, `SystemUUID` and `ROM` in both configs (`PlatformInfo > Generic`).
4. **DSDT.** `ACPI/DSDT.aml` is my BIOS 1.0 DSDT with two changes: `_OSI` -> `XOSI` (brightness keys) and the `_S3`
   removal. On another BIOS, dump yours (from Linux: `sudo cat /sys/firmware/acpi/tables/DSDT > DSDT.aml`) and make the
   same two changes, or remove `DSDT.aml` from `ACPI > Add` and accept that brightness keys and sleep may break.
5. **Install macOS** from the stick (F12 boot menu), then boot the new install through the stick.
6. **Copy the EFI to the SSD**, this time with the **system** `config.plist` (and your SMBIOS). Boot from the SSD.
7. **Install WhateverXe Graphics 0.4.6** ([releases](https://github.com/b00t0x/WhateverXe-Graphics/releases); the
   WhateverXe 0.9.0 in this EFI needs it) and reboot.
8. **Run the post-install** (next sections), then install NullMoth 3.3 with its own installer.

### Boot-args of the system config

```
keepsyms=1 debug=0x100 msgbuf=4194304 -g15diag IGLogLevel=3 -allow3d amfi_get_out_of_my_way=1 gfxrst=1 -g15pm
-igfxdvmt -wexdbg wexblmin=4900 -wex-blmin=4900 nvfb=1 nvaccel=1 acpi=0xC -g15fan-rtxpm-corte -nvmefaspm wexg15psr=3
wexg15unstick=31 -wex-g15-gsync -wex-g15-ccsreset-off -wex-g15-noccs nvfbheads=4 -g15fbsrwc hcmode=4
hcpower=4,2 hcpl1=55,157 -g15egpu -wex-tgl-no-posh wexg15unimem=8191 -xeguc-modo3 -xeguc-nogucrc -xeguc-prio
```

- Required: `-allow3d amfi_get_out_of_my_way=1 -igfxdvmt gfxrst=1 -g15pm wexblmin=4900 -wex-blmin=4900 nvfb=1
  nvaccel=1`. GuC 70 needs no boot-arg (XeGuC turns itself on); `-disablegfxfirmware` turns it off.
- Scheduler 3 (XeGuC 0.2.0-beta): `-xeguc-modo3 -xeguc-nogucrc -xeguc-prio`. Remove the three to go back to
  scheduler 4 with the same kexts.
- Strongly recommended: `-wex-g15-noccs` (compute engine off).
- Optional: `-g15fan-rtxpm-corte` (cut RTX power when idle), `wexg15psr=3` (PSR), `wexg15unstick=31` (helps GPU
  hang recovery), `-g15egpu` (RTX as an external GPU), `nvfbheads=4` (NullMoth's recommended display heads),
  `-g15fbsrwc` (faster RTX stop), `-nvmefaspm` (ASPM L1 on both NVMe drives), `-wex-g15-gsync -wex-g15-ccsreset-off`
  (GPU reset details in the WhateverXe fork), `hcmode=4 hcpower=4,2 hcpl1=55,157` (IntelHybridCores),
  `-wex-tgl-no-posh` (POSH off on render contexts, from moliyu, WhateverXe#294) and `wexg15unimem=8191` (UHD shared
  memory in MB; without it macOS gives 1536 MB).
- Logging only, safe to remove: `keepsyms=1 debug=0x100 msgbuf=4194304 -g15diag IGLogLevel=3 -wexdbg acpi=0xC`.

## EFI contents

- `EFI/OC/config.plist`: system config. `EFI/OC/config-install.plist`: installer config.
- `EFI/OC/ACPI` (sources in `acpi-src/`, comments in Portuguese):
  - `SSDT-AWAC`, `SSDT-EC-USBX`, `SSDT-PLUG-ALT` (Dortania) and `SSDT-PNLF`.
  - `SSDT-XOSI`: Windows `_OSI` strings on macOS.
  - `SSDT-DeepIdle`: `\_SB.LPS0` / `\_GPE.LXEN`, for S0 sleep.
  - `SSDT-LIDWAKE`: lid `PRW0` = EC GPE 0x6E, so the lid wakes from Deep Idle.
  - `SSDT-RTXKEXT`: `GOFF` / `GONN`, used by G15Fan to cut RTX power.
  - `SSDT-PS2K-RMCF`: VoodooPS2 settings.
  - `SSDT-BTRK`: holds the Intel Bluetooth in reset while it is off (about 0.5 W less).
- `EFI/OC/Kexts`:
  - Lilu 1.7.3, VirtualSMC 1.3.9 (+ SMCBatteryManager, SMCProcessor), RestrictEvents 1.1.7, NVMeFix 1.1.4.
  - AirportItlwm 2.4.0, BlueToolFixup 2.7.3, RealtekRTL8111 3.0.0.
  - IntelBluetoothFirmware / IntelBTPatcher from my
    [fork](https://github.com/rodgod-rr/IntelBluetoothFirmware/tree/usb-idle) (2.5.3 + USB idle).
  - USBToolBox 1.2.0 + UTBDefault, XHCI-unsupported.
  - VoodooPS2Controller 2.3.8, VoodooI2C 2.9.1 + VoodooI2CHID, BrightnessKeys 1.0.4.
  - AMFIPass-Mod 1.4.1.
  - WhateverGreen 1.7.2: only for `config-install.plist`.
  - **My builds:**
    - `WhateverXe` (fork above).
    - `XeGuC` 0.2.0-beta.4 + `XeGuCFirmware` 0.1.0 ([repository](https://github.com/rodgod-rr/XeGuC)): GuC 70
      scheduling (Apple's scheduler 3) and SLPC; the firmware kext carries Intel's `tgl_guc_70.bin`, unmodified.
    - `G15Fan` (source in `src/`): fans and thermal profiles via Dell WMAX, RTX power cut, EC wake arming,
      keyboard-light timeout.
    - `G15PM` (source in `src/`): CPU power management (HWP, turbo, C-states, EPP; the XE-PM part of NootedGreen), the
      RTX hooks, and USB idle for the webcam and keyboard light.
    - `AudShim` (source in `src/`): speakers, microphone, headphone jack and headset microphone.
    - `IntelHybridCores` ([repository](https://github.com/rodgod-rr/IntelHybridCores)): P-core/E-core scheduling and
      the package PL1.

NullMoth (the RTX driver) is not in the EFI; its installer puts it in `/Library/Extensions`.

## Post-install (in macOS)

Run it after installing WhateverXe Graphics 0.4.6, from this repository's folder:

```
sudo bash install-macos.sh check      # shows what is installed, changes nothing
sudo bash install-macos.sh install    # applies everything, then reboot
```

1. **Metal driver:** nothing to apply; `check` confirms the Metal leak fix that the package has carried since 0.4.4
   ([WhateverXe#47](https://github.com/b00t0x/WhateverXe/issues/47)).
2. **VA driver patches** (`post-install/macos-patch-wex-va.sh`): fix H.264 hardware decode on Tahoe and two crashes
   in the video service. The original driver is backed up to `/Library/G15-uhd` and every patch checks its bytes first.
3. **Metal shim `stencilfix`** (`prebuilt/stencilfix`): fixes wrong stencil reads (white blocks in 3D apps).
4. **Metal compute patches** (`post-install/macos-mtl-*.sh`, from my Graphics fork; each one checks its bytes first and
   `remove` puts them back):
   - `btprefetch`: binding-table prefetch 31 -> 0 in the compute interface descriptor. The hardware prefetched leftover
     entries of earlier kernels and faulted on freed pages (CAT_ERROR bursts and GPU resets under Vision/Live Text,
     [WhateverXe#239](https://github.com/b00t0x/WhateverXe/issues/239)).
   - `sba3d`: compute STATE_BASE_ADDRESS programmed in 3D mode, then back to GPGPU (Wa_1607854226, as Mesa does).
   - `wino16-sel`: the fp16 variants of the Intel MPS fused Winograd convolution are wrong on this GPU (Vision OCR
     found no text); they are taken out of the selector and the fp32 fused kernel stays.
5. **Audio HAL plug-in XeSpeakers** (`prebuilt/audio`): creates "Alto-falantes internos" / "Fones de ouvido" and
   "Microfone interno" / "Microfone do fone".
6. **G15.app** for your user (`prebuilt/G15.app-installer`): Fn keys, keyboard light, profiles and fans, menu-bar
   temperatures, RTX selector and permission prompts. Its menus are in Portuguese; it needs the `G15Fan` and `G15PM`
   kexts.
7. **pmset:** battery display 3 min / sleep 5 min, AC display 5 min / sleep 15 min, `hibernatemode 0`, `standby 0`.

**Reinstalling WhateverXe Graphics undoes steps 2-4:** run `install-macos.sh install` again afterwards. With AMFI on,
sign again with your own identity afterwards (see [AMFI and your own keys](#amfi-and-your-own-signing-keys)).

To rebuild `prebuilt/`: `src/G15.app/build.sh`, `src/AudShim/XeSpeakers/build.sh`, `src/stencilfix/build-mac.sh`.

## Apple's scheduler 3 on GuC 70 (beta, on in this EFI since 2026-12-15)

XeGuC 0.2.0-beta runs Apple's own GuC scheduler ("scheduler 3", `IGGuC`) on top of GuC 70, with the dependency
handling of Apple's firmware done on the host, as on a real Mac. On my machine it passes Vision (8 parallel document
requests), heavy compiles and games, and sleep/wake, and it is the setup I use every day; it is still **beta**.

- Needs the WhateverXe build in this EFI (branch `modo3-oficial-090`) and `-xeguc-modo3 -xeguc-nogucrc -xeguc-prio`.
- Back to scheduler 4 (the 0.1.x behaviour): remove those three boot-args; the kexts stay.
- Reporting a GPU hang: add `xeguc-modo3-panicn=3` (panic with the queue and engine state on the third
  `eventTimeout`). Switches and details: [XeGuC](https://github.com/rodgod-rr/XeGuC).
- Keep a rescue USB with the previous EFI.

## Credits

[Acidanthera](https://github.com/acidanthera) (OpenCore, Lilu, VirtualSMC and friends),
[b00t0x/WhateverXe](https://github.com/b00t0x/WhateverXe) and [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor),
[NullMoth](https://github.com/nullmoth/nvidia-macos-driver),
[OpenIntelWireless](https://github.com/OpenIntelWireless) and
[lshbluesky/IntelBluetoothFirmware](https://github.com/lshbluesky/IntelBluetoothFirmware),
[VoodooI2C](https://github.com/VoodooI2C/VoodooI2C), [USBToolBox](https://github.com/USBToolBox),
[NootedGreen](https://github.com/sgiammori/NootedGreen) (XE-PM in G15PM),
[JulioNectar's XPS 13 Plus project](https://github.com/JulioNectar/Hackintosh-XPS13Plus-IrisXe-Tahoe) (AudShim origin),
[Dortania](https://dortania.github.io/OpenCore-Install-Guide/).
Each component keeps its own license. AudShim is under the "Thou Shalt Not Profit" license (see `src/AudShim`).
WhateverXe.kext embeds the Intel ADL-S display microcontroller firmware (`adls_dmc_ver2_01.bin`) and XeGuCFirmware.kext
the Intel GuC firmware (`tgl_guc_70.bin`), both from linux-firmware and redistributed under the Intel license in
[`LICENSE.i915`](LICENSE.i915).

Built with a lot of help from Claude (Anthropic). Use at your own risk.
