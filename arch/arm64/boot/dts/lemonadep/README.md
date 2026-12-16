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
| GPU | `gpu-a660` / `gpu=1 metal=1` | the kernel's bring-up draws (adreno=22, 2026-12-15); iOS's first submissions run (<1 ms each), then the window server sends no more: black screen |
| Sound, camera, Wi-Fi, haptics | | not done (the audio DSP runs, for the battery) |

`tools/boards.py status lemonadep` on the main branch lists every feature with what it still needs.

## Booting iOS 27

The boot arguments that work are the profile's (`device/oneplus/lemonadep/product.json`, `bootargs`):
`opencore build` writes them into the EFI folder's `config.plist`, which is not committed.

1. **The phone's own files**, from Android with root (KernelSU here), before `userdata` is erased:
   `tools/opencore.sh dump --root` (into `boot/opencore/out/lemonadep`). The firmware that goes in the small
   image is taken from it into `firmware/lemonadep/fw/` (not committed: it is the phone's, signed for it):
   `a660_gmu.bin a660_sqe.fw a660_zap.*` from `vendor/firmware`, `adsp.mdt adsp.b*` from
   `vendor/firmware_mnt/image`.
2. **The images**, from the IPSW (`iPhone12,1_27.2_24B119_Restore.ipsw`), as `darwin/README.md` says: the system
   image (`mkimage26.py --prune`), and `root26-darwin.sh`'s small image and `flashboot.apfs`. For the GPU, also
   `ARCTURUS_CHIP=a660 darwin/userland/arcturus.sh` (ArcturusEngine for the Adreno 660).
3. **The system image on `userdata`.** This bootloader's fastboot has no `fetch`, and fastboot 37 failed
   (bad_alloc) sending a 4.6 GB raw image: it was sent from fastbootd (`fastboot reboot fastboot`) as Android
   sparse pieces of under 256 MB each, flashed to `userdata` one after the other, and checked by hash.
4. **The EFI folder**:
   `tools/opencore.sh build boot/opencore/out/lemonadep -o boot/opencore/out/ios27 --resident IOS/flashboot.apfs --root-image IOS/root26-darwin.apfs`.
   The bootloader's fastboot product is `lahaina`: the EFI's Product was set to `oneplus9pro,lahaina` by hand
   (2026-12-14); check what the build wrote.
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
- The audio DSP's image is relocatable (linked at 0x87300000, the reserved memory is at 0x86100000), and its
  battery manager numbers its properties as Linux's `qcom_battmgr.c` and reports whole percent and degrees:
  hence `battmgr-linux-numbers` and `battmgr-unit-scale = <100>` in `board.dts`. It said 91% where OnePlus's
  recovery said 100% (charging, 8.70 V of 8.70 V): OnePlus shows a level of its own over the gauge's.
- A crash of the phone (not of the kernel) lands in the bootloader's RamDump screen, then in fastboot: harmless.
- `loader_show_log=WORD` with `Misc > Debug > ReturnAfter` (seconds) in `config.plist` is the only log there is
  without Android: the kernel stops after that long and its lines with WORD stay on the screen.
