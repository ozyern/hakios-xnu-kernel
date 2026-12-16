#!/bin/bash
# The OnePlus 9 Pro's own firmware, from its dump (tools/opencore.sh dump --root) into firmware/lemonadep/fw/, where
# darwin/userland/root26-darwin.sh (BOARD=lemonadep) puts it in the small image. It is the phone's, signed for it:
# never committed (firmware/ is ignored), taken again from the phone.
#
#   device/oneplus/lemonadep/firmware.sh [DUMP]      DUMP: boot/opencore/out/lemonadep (default)
#
# The GPU's (gpu-a660): a660_gmu.bin, a660_sqe.fw and the zap shader, from /vendor/firmware.
# The audio DSP's (adsp: the battery): adsp.mdt and adsp.b00 to adsp.b25, from /vendor/firmware_mnt/image.
set -euo pipefail
R=$(cd "$(dirname "$0")/../../.." && pwd)
DUMP=${1:-$R/boot/opencore/out/lemonadep}
F=$DUMP/firmware/vendor
OUT=$R/firmware/lemonadep/fw
if [ ! -d "$F/firmware" ] || [ ! -d "$F/firmware_mnt/image" ]; then
	echo "firmware.sh: no $F/firmware and $F/firmware_mnt/image: dump the phone first (tools/opencore.sh dump --root)" >&2
	exit 1
fi
mkdir -p "$OUT"
cp "$F"/firmware/a660_gmu.bin "$F"/firmware/a660_sqe.fw "$F"/firmware/a660_zap.mdt "$F"/firmware/a660_zap.b0* "$OUT"/
cp "$F"/firmware_mnt/image/adsp.mdt "$F"/firmware_mnt/image/adsp.b[0-9][0-9] "$OUT"/
echo "firmware.sh: $(ls "$OUT" | wc -l) files in $OUT ($(du -sh "$OUT" | cut -f1))"
