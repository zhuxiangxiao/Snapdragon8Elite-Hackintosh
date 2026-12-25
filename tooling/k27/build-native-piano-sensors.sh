#!/bin/bash
# Build package/PianoSensors (the ADSP sensor hub: level 1 a read-only survey, level 2 the FastRPC reverse file service from the
# owner's sensor pack on the ESP, level 3 the SNS client's SUID lookups and attributes, level 4 the light and accelerometer streams
# over PianoAuto's AutoStream/AutoLight) as a k27 native kext: the host tests first (tests/run-host-tests.py: the protocol codecs, the
# guard, the policies, the client and the streams against a simulated hub, the pack loader on an mtools FAT32 image, the kernel's
# no-FP/no-libc compile; then PianoAuto's, whose stream code is linked in), the copies checked against their originals, then the
# objects in out/native-kexts/PianoSensors for tooling/k27/kext/PianoSensors.json. Inert without the boot argument piano-sensors
# (docs/drivers/sensors.md). No pack, registry or vendor file is in the build: level 2 reads the owner's pack from the ESP at run time.
#   environment: PIANO_K27_TREE (the k27 tree, read only: its compile recipes), K27_OBJ (default k27-native-obj), CC (host compiler
#                for the tests, default cc), K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-tree.sh"; K=$PIANO_K27_TREE
P=$D/drivers/PianoSensors; O=$D/out/native-kexts/PianoSensors
HID=$K/out/x12377/inc-hid
[ -f "$HID/IOKit/hidevent/IOHIDEventService.h" ] || { echo "Error: no IOKit/hidevent headers at $HID" >&2; exit 1; }
mkdir -p "$O"
python3 "$P/tests/run-host-tests.py" > "$O/host-tests.log" 2>&1 \
  || { tail -20 "$O/host-tests.log" >&2; echo "Error: PianoSensors host tests failed" >&2; exit 1; }
tail -1 "$O/host-tests.log"
python3 "$D/drivers/PianoAuto/tests/run-host-tests.py" --only c --only kernel > "$O/host-tests-auto.log" 2>&1 \
  || { tail -20 "$O/host-tests-auto.log" >&2; echo "Error: PianoAuto host tests failed" >&2; exit 1; }
tail -1 "$O/host-tests-auto.log"
# The copies stay byte for byte their originals (but for their provenance lines), which their owners never have to change.
for f in FatVolume.c FatVolume.h; do
  diff <(tail -n +4 "$P/$f") <(tail -n +2 "$D/drivers/PianoPower/$f") > /dev/null \
    || { echo "Error: drivers/PianoSensors/$f has drifted from drivers/PianoPower/$f" >&2; exit 1; }
done
diff <(tail -n +4 "$P/SmmuStream.h" | sed 's/namespace pianosensors/namespace pianousb/') <(tail -n +2 "$D/drivers/PianoDwc3/SmmuStream.h") \
  > /dev/null || { echo "Error: drivers/PianoSensors/SmmuStream.h has drifted from drivers/PianoDwc3/SmmuStream.h" >&2; exit 1; }
python3 "$D/tooling/k27/build-native-kext.py" PianoSensors "$P/PianoSensors.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  "$P/SensorsRpc.c" "$P/SensorsArena.c" "$P/SensorsPack.c" "$P/SensorsSsc.c" "$P/SensorsPb.c" "$P/SensorsClient.c" "$P/SensorsGuard.c" \
  "$P/SensorsPolicy.c" "$P/SensorsFixed.c" "$P/SensorsOrient.c" "$P/SensorsLoad.c" "$P/FatVolume.c" "$P/SensorsStream.c" "$P/SensorsAddon.c" \
  "$D/drivers/PianoAuto/AutoStream.c" "$D/drivers/PianoAuto/AutoLight.c" \
  -I "$P" -I "$D/drivers/PianoAuto" -I "$D/drivers/include" -I "$HID" -I "$K/out/x12377/inc-gfx" -I "$K/out/x12377/storage-abi/include" \
  -D U:TARGET_OS_OSX -D TARGET_OS_OSX=1 \
  --obj "${K27_OBJ:-k27-native-obj}"
KERNEL=${K27_KERNEL:-$K/out/k27/kernel-k27-0059-native.macho}
# PianoPower's client contract (PianoAdspContract.h) and NativeUfs's partition reader come from those kexts (libraries in
# PianoSensors.json, both linked before PianoSensors in configs/k27-native-kexts.txt), resolved by the KC link.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _piano_adsp_ \
  --library-prefix _piano_qrtr_ --library-prefix _native_ufs_part_ \
  --library-prefix __ZN17IOHIDEventService --library-prefix __ZNK17IOHIDEventService --library-prefix __ZTV17IOHIDEventService \
  --library-prefix __ZN10IOHIDEvent --library-prefix __ZNK10IOHIDEvent --library-prefix __ZTV10IOHIDEvent \
  --library-prefix _sm8750_apps_smmu_owner | cut -c1-160 >&2
