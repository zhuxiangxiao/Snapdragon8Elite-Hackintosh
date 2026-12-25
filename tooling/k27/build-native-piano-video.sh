#!/bin/bash
# Build drivers/PianoVideo (SM8750 Iris VPU 3.5: 4K/8K H.264/HEVC/VP9/AV1 decode + H.264/HEVC encode + zero-copy IOSurface SMMU).
#   environment: PIANO_K27_TREE, K27_OBJ (default k27-native-obj), CXX/CC (default c++/cc),
#                HOST_CXX (the Darwin ObjC++ serializer tests; default: xcrun clang++ on
#                Darwin, clang++ elsewhere), K27_KERNEL, PIANO_VIDEO_FW
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-tree.sh"; K=$PIANO_K27_TREE
P=$D/drivers/PianoVideo; O=$D/out/native-kexts/PianoVideo
mkdir -p "$O/host-tests" "$O/gen" "$O/host-tests/enc_stubs/IOKit" "$O/host-tests/enc_stubs/kern" "$O/host-tests/enc_stubs/pexpert"
CC_HOST_FLAGS=(); CC_HOST_LIBS=()
if [ "$(uname)" != Darwin ]; then CC_HOST_FLAGS=(-I "$D/drivers/include/linux-host"); CC_HOST_LIBS=(-lcrypto); fi
"$D/drivers/include/tests/run.sh"
python3 "$D/drivers/common/tests/run-firmware-tests.py"
for f in FatVolume.c FatVolume.h QcomMdt.c QcomMdt.h; do
  diff <(tail -n +4 "$P/$f") <(tail -n +2 "$D/drivers/PianoPower/$f") > /dev/null \
    || { echo "Error: drivers/PianoVideo/$f has drifted from drivers/PianoPower/$f" >&2; exit 1; }
done
for f in Sm8750Scm.c Sm8750Scm.h; do
  diff <(tail -n +4 "$P/$f") <(tail -n +2 "$D/drivers/PianoPower/$f") > /dev/null \
    || { echo "Error: drivers/PianoVideo/$f has drifted from drivers/PianoPower/$f" >&2; exit 1; }
done

CXX_FLAGS=(-std=c++20 -O1 -g -Wall -Wextra -Werror)
if [ "$(uname)" != Darwin ]; then
  export ASAN_OPTIONS="${ASAN_OPTIONS:-halt_on_error=1:detect_leaks=0}"
  export UBSAN_OPTIONS="halt_on_error=1${UBSAN_OPTIONS:+:$UBSAN_OPTIONS}"
fi

for t in video_host geometry_host direct_host session_host stream_host hevc_host hevc_random_access_host enc_host vt_enc_host vt_encode_e2_contract_host; do
  "${CXX:-c++}" "${CXX_FLAGS[@]}" -I "$P" -I "$P/vt" -I "$D/drivers/include" ${CC_HOST_FLAGS[@]+"${CC_HOST_FLAGS[@]}"} \
    "$P/tests/$t.cpp" ${CC_HOST_LIBS[@]+"${CC_HOST_LIBS[@]}"} -o "$O/host-tests/$t"
  "$O/host-tests/$t"
done
# The owned v9 HEVC fixtures are not committed (OSS hygiene) and ffprobe is a host tool: run the
# file check only when both are present, so a clean clone skips it with a note instead of failing.
if [ -f "$P/tests/fixtures/v9/main10-1080.mp4" ] && [ -f "$P/tests/fixtures/v9/main8-1080.mp4" ] && command -v ffprobe >/dev/null 2>&1; then
  python3 "$P/tests/hevc_files_host.py" --host "$O/host-tests/hevc_host" "$P/tests/fixtures/v9/main10-1080.mp4" "$P/tests/fixtures/v9/main8-1080.mp4"
else
  echo "PianoVideo: optional v9 HEVC .mp4 fixtures or ffprobe absent; skipping hevc_files_host.py" >&2
fi
python3 "$P/tests/enc_stream_check.py" --self-test
python3 "$P/tests/fixture_host.py"

for t in vt_host vt_surface_host vt_sync_host vt_contract_host vt_cancel_host; do
  "${CXX:-c++}" "${CXX_FLAGS[@]}" -I "$P" -I "$P/vt" -I "$D/drivers/include" ${CC_HOST_FLAGS[@]+"${CC_HOST_FLAGS[@]}"} \
    "$P/tests/$t.cpp" ${CC_HOST_LIBS[@]+"${CC_HOST_LIBS[@]}"} -o "$O/host-tests/$t"
  "$O/host-tests/$t"
done

for h in IOKit/IOLib.h IOKit/IOService.h IOKit/IOUserClient.h IOKit/IOMemoryDescriptor.h kern/task.h kern/thread.h kern/clock.h pexpert/pexpert.h; do
  echo '#include "EncHostFixture.h"' > "$O/host-tests/enc_stubs/$h"
done
"${CXX:-c++}" "${CXX_FLAGS[@]}" -I "$O/host-tests/enc_stubs" -I "$P/tests" -I "$P" -I "$P/vt" -I "$D/drivers/include" \
  ${CC_HOST_FLAGS[@]+"${CC_HOST_FLAGS[@]}"} "$P/tests/vt_enc_host_session.cpp" "$P/vt/PianoVideoVTEncHost.cpp" \
  -lpthread ${CC_HOST_LIBS[@]+"${CC_HOST_LIBS[@]}"} -o "$O/host-tests/vt_enc_host_session"
"$O/host-tests/vt_enc_host_session"

# Host C++ compiler for the Objective-C++ serializer tests below: HOST_CXX (or CXX) wins; the
# default is platform-aware — xcrun clang++ on Darwin, clang++ elsewhere — so a clean Linux
# clone never invokes xcrun. The framework-linked tests stay Darwin-gated either way.
if [ -n "${HOST_CXX:-}" ]; then
  read -r -a HOST_CXX <<< "$HOST_CXX"
elif [ -n "${CXX:-}" ]; then
  read -r -a HOST_CXX <<< "$CXX"
elif [ "$(uname)" = Darwin ]; then
  HOST_CXX=(xcrun clang++)
else
  HOST_CXX=(clang++)
fi

if [ "$(uname)" = Darwin ]; then
  "${HOST_CXX[@]}" -std=c++20 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations \
    "$P/tests/vt_serializer_host.mm" -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox \
    -o "$O/host-tests/vt_serializer_host"
  "$O/host-tests/vt_serializer_host"
  "${HOST_CXX[@]}" -std=c++20 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations \
    "$P/tests/vt_enc_serializer_host.mm" -framework Foundation -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox \
    -o "$O/host-tests/vt_enc_serializer_host"
  "$O/host-tests/vt_enc_serializer_host"
fi

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/QcomMdt.c" -o "$O/host-tests/QcomMdt.o"
"${CXX:-c++}" "${CXX_FLAGS[@]}" -I "$P" -I "$P/vt" -I "$D/drivers/include" ${CC_HOST_FLAGS[@]+"${CC_HOST_FLAGS[@]}"} \
  "$P/tests/bringup_host.cpp" "$O/host-tests/QcomMdt.o" ${CC_HOST_LIBS[@]+"${CC_HOST_LIBS[@]}"} -o "$O/host-tests/bringup_host"
# The owner's firmware copy: PIANO_VIDEO_FW (explicit), the sibling mainline checkout, or the
# repo-local unit-fw directory (PIANO_VIDEO_FW_LOCAL overrides that last path). Never in the kext.
FW=${PIANO_VIDEO_FW:-$D/../xiaomipad-8pro-mainline/firmware/qcom/sm8750/vpu35_4v.mbn}
[ -f "$FW" ] || FW=${PIANO_VIDEO_FW_LOCAL:-$D/local/unit-fw/qcom/sm8750/vpu35_4v.mbn}
# Both verified vpu35_4v.mbn variants are accepted (the pins committed in drivers/PianoVideo/VideoHw.h kFirmwarePins): the
# host's copy is pinned as whichever verified variant it is, and an unverified file is refused rather than pinned as it
# stands. When this host lacks the file, the newer device-verified pin still stands (the kext reports it missing at run time).
FW_PIN_OS3="2409160:95c5882f9b66b93ad2635604b7db563cc310481e017fa6b82e0ce6cbb9eae01b"   # OS3.0.303.0 stock odm_a
FW_PIN_OS4="2413256:299d8d85e911ff85e0a62f85bdd33779fc17a4af58da291fd23958faef3f4469"   # newer mainline (device-verified)
FW_SPEC="$FW_PIN_OS4"
if [ -f "$FW" ]; then
  FW_ACTUAL=$(python3 -c 'import hashlib,sys
data = open(sys.argv[1], "rb").read()
print("%d:%s" % (len(data), hashlib.sha256(data).hexdigest()))' "$FW")
  case "$FW_ACTUAL" in
    "$FW_PIN_OS3"|"$FW_PIN_OS4") FW_SPEC="$FW_ACTUAL" ;;
    *) echo "Error: $FW is not a verified vpu35_4v.mbn (want $FW_PIN_OS3 or $FW_PIN_OS4, got $FW_ACTUAL)" >&2; exit 1 ;;
  esac
fi
VIDEO_HOST_FW=$([ -f "$FW" ] && echo "$FW" || true) "$O/host-tests/bringup_host"

python3 "$D/tooling/persist/firmware.py" stage --kext PianoVideo --header "$O/gen/PianoVideoFirmwarePins.h" \
  --source "$O/gen/PianoVideoFirmware.c" "$FW=$FW_SPEC"

python3 "$D/tooling/k27/build-native-kext.py" PianoVideo \
  "$P/PianoVideo.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  "$P/PianoVideoExtraRam.cpp" "$P/FatVolume.c" "$P/QcomMdt.c" "$P/Sm8750Scm.c" \
  "$P/vt/PianoVideoVTParavirt.cpp" "$P/vt/PianoVideoVTHost.cpp" "$P/vt/PianoVideoVTEncHost.cpp" \
  "$D/drivers/common/PianoFirmware.cpp" "$D/drivers/common/PianoFirmwareCore.c" \
  "$D/drivers/common/PianoFirmwareZlib.c" "$O/gen/PianoVideoFirmware.c" \
  -I "$P" -I "$P/vt" -I "$D/drivers/common" -I "$O/gen" \
  -D U:TARGET_OS_OSX -D TARGET_OS_OSX=1 \
  --obj "${K27_OBJ:-k27-native-obj}"

KERNEL=${K27_KERNEL:-$K/out/k27/kernel-k27-${K27_TREE_TOP:-0066}-native.macho}
# PianoA830's lock words (DRV-2, the secure-call lock, the shared multimedia votes' lock and state) and NativeUfs's partition reader (the firmware loader's ESP source) come from
# those kexts (libraries in PianoVideo.json, both linked before PianoVideo in configs/k27-native-kexts.txt), resolved by the KC link.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _sm8750_rpmh_drv2_owner \
  --library-prefix _sm8750_scm_owner --library-prefix _sm8750_apps_smmu_owner --library-prefix _piano_mm_votes --library-prefix _native_ufs_part_ | cut -c1-160 >&2
