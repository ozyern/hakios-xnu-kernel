# OnePlus 9 Pro (`lemonadep`)

| | |
| --- | --- |
| Device | OnePlus 9 Pro (seen on an LE2123) |
| SoC | Snapdragon 888 (sm8350, lahaina); `soc.dtsi` |
| State | iOS 27 (24B119) boots to the home screen from the phone's own flash, seen 2026-12-16: touch, buttons and the battery work; the GPU is not used yet (`gpu=0`). |

**This boot erases Android's data.** The iOS system image is written over the `userdata` partition. Android's
own partitions are left alone: `fastboot -w` gives Android an empty `userdata` again, and it boots. OpenDuet,
the loader and the kernel are never written to the phone: they are started with `fastboot boot` and run from
RAM. It needs an unlocked bootloader.

## State

| What | Feature / boot argument | State |
| --- | --- | --- |
| Boot to the home screen | `root_apfs=ufs_userdata ufs=2 cpus=8` | seen 2026-12-16, 24B119 (with `gpu=0`) |
| Touch | `touch-s3908` / `touchscreen=1` | seen 2026-12-15 |
| Buttons | `buttons-pmic` / `buttons=1` | seen 2026-12-15 (power; volume reaches backboardd) |
| Battery, charging | `adsp` / `adsp=1` | seen 2026-12-16: level and charging shown by iOS |
| CPU frequency | `cpufreq-epss` / `cpufreq=1` | brought up; `cpufreq=1` made backboardd crash, so `cpufreq=0` |
| Brightness | `backlight { }` / `backlight=` | not done (the bootloader's level stays) |
| Temperature | `thermal { }` / `thermal=` | not done |
| GPU | `gpu-a660` / `gpu=1 metal=1 metal_not=SpringBoard` | iOS draws on the Adreno 660, seen 2026-12-16 (Settings, widgets, icons, Safari, touch working alongside): only with SpringBoard kept off the GPU. Black bars remained on iOS 27's poster wallpaper (MercuryPosterExtension) with UBWC and GMEM off, none on a plain one; ArcturusEngine's private memory was sized for the A635's 2 SPs (now `a6xx::kNumSpCores`, 3), not yet seen on the phone. Icons were missing in some runs (unresolved). `adreno_speed=5`: 840 MHz |
| Bluetooth | `bluetooth-wcn-uart` / `bt=2` | wired for the QCA6490 (UART QUP 2 SE 4, BT_EN gpio 65), linux-firmware's `hpbtfw21.tlv` and `hpnv21.bin` in `fw/`: not yet seen on the phone |
| Wi-Fi | | not done: the QCA6490 is on PCIe 0, which needs a PCIe host, MHI and ath11k's PCI path |
| Sound, camera, haptics | | not done (the audio DSP runs, for the battery) |

`tools/boards.py status lemonadep` on the main branch lists every feature with what it still needs.

## Booting iOS 27

The boot arguments that work are the profile's (`device/oneplus/lemonadep/product.json`, `bootargs`):
`opencore build` writes them into the EFI folder's `config.plist`, which is not committed.

1. **The phone's own files**, from Android with root (KernelSU here), before `userdata` is erased:
   `tools/opencore.sh dump --root` (into `boot/opencore/out/lemonadep`), then
   `device/oneplus/lemonadep/firmware.sh`: the GPU's and the audio DSP's firmware into `firmware/lemonadep/fw/`
   (not committed: it is the phone's, signed for it). Keep the dump: it cannot be taken again once Android's
   data is gone (`fastboot -w` and a rooted Android bring it back).
2. **The images**, from the IPSW (`iPhone12,1_27.2_24B119_Restore.ipsw`), as `darwin/README.md` says, in this
   order: the system image (`mkimage26.py --prune`); for the GPU, ArcturusEngine for the Adreno 660
   (`ARCTURUS_CHIP=a660 darwin/userland/arcturus.sh`; it needs meson and ninja, pip-installed in
   `$XNUDEPS/build/mesa/venv`, that directory first in `PATH`); then
   `BOARD=lemonadep bash darwin/userland/root26-darwin.sh`: the small image (`root26-darwin.apfs`, with the
   firmware of step 1 and ArcturusEngine) and `flashboot.apfs`.
3. **The system image on `userdata`.** This bootloader's fastboot has no `fetch`, and fastboot 37 failed
   (bad_alloc) on the 4.6 GB raw image. Cut it in Android sparse pieces and check them:
   `tools/sparse-split.py split system27.img sparse/` and `tools/sparse-split.py verify sparse/ system27.img`,
   then from fastbootd (`fastboot reboot fastboot`):
   `for p in sparse/part*.simg; do fastboot flash userdata "$p" || break; done` (23 pieces, 24B119).
4. **The EFI folder**:
   `tools/opencore.sh build boot/opencore/out/lemonadep -o boot/opencore/out/ios27 --resident IOS/flashboot.apfs --root-image IOS/root26-darwin.apfs`.
   The boot arguments and the fastboot names (`oneplus9pro,lahaina`: the dump says the first, the bootloader the
   second) come from the profile, which the dump finds by its `aliases`.
5. **The boot**, from the bootloader (Power + Volume Down; not fastbootd):
   `tools/opencore.sh pack boot/opencore/out/ios27/EFI -o ios27.img` and `fastboot boot ios27.img`.
   A few minutes on the Apple logo, then the lock screen.

Somebody else can reproduce this from the main branch and their own phone and IPSW: nothing in the boot is
unpublished, but the firmware and the Apple files are not redistributed.

## Where the values come from

The phone's Android device tree (`boot/opencore/out/lemonadep/dtb/android.dts`, from its boot image: never
committed), Linux's sm8350 drivers, and Mu-Silicium's OnePlus 9 (`lemonade`) port, whose memory map this phone
shares. `board.dts` says, section by section, which.

## Notes

- `cpus=` must be given: without it the loader adds `cpus=1`, and with one core iOS sat over 10 minutes on the
  Apple logo (lsd's first scan). With `ufs=2` the loader keeps core 0, so `cpus=8` gives the kernel seven.
- `adreno_counter=0` is needed with the GPU: the GCC frequency counter's measurement ends the kernel.
- The GPU (2026-12-16): give it to SpringBoard and SpringBoard dies at once and again: six render pipelines refused
  ("the descriptor names no vertex function") and no precompiled pipelines for this GPU, then a new pid. With no
  SpringBoard there is nothing to draw, and the screen stays black while the window server's few submissions all
  succeed. `metal_not=SpringBoard` (ArcturusEngine of 2d101f8c and later) keeps it on its own drawing, and iOS comes
  up on the GPU. `loader_show_log=ArcturusEngine` shows what each process's plug-in says.
- The GPU's boot arguments, for when the screen is right: `gpu=1 metal=1 adreno_counter=0 gpu_recover=1
  metal_not=SpringBoard` in place of `gpu=0 metal=0`; the profile keeps `gpu=0` until then.
- The A660's highest bank bit is 16 (LPDDR5), the 642L's 14: adreno.c wrote 14's UBWC registers on every phone, and
  compressed surfaces came back with black lines. It now takes the board's `highest-bank-bit`.
- The audio DSP's image is relocatable (linked at 0x87300000, the reserved memory is at 0x86100000), and its
  battery manager numbers its properties as Linux's `qcom_battmgr.c` and reports whole percent and degrees:
  hence `battmgr-linux-numbers` and `battmgr-unit-scale = <100>` in `board.dts`. It said 91% where OnePlus's
  recovery said 100% (charging, 8.70 V of 8.70 V): OnePlus shows a level of its own over the gauge's.
- A crash of the phone (not of the kernel) lands in the bootloader's RamDump screen, then in fastboot: harmless.
- `loader_show_log=WORD` with `Misc > Debug > ReturnAfter` (seconds) in `config.plist` is the only log there is
  without Android: the kernel stops after that long and its lines with WORD stay on the screen.
