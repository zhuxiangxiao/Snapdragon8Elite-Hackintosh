#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# FD A (out/fd/piano-uefi-A-bundled.fd) with every delta of firmware/patches/: tooling/firmware/setup-mu.sh, then
# tooling/unixnu.sh build firmware (DarwinBoot from out/deps/DarwinBoot with firmware/patches/darwinboot/), checked and stamped:
#   <fd>.ram-payload-first   its SHA-256: UniXNU.efi has firmware/patches/unixnu/0001 (a boot image's RAM payload wins over the ESP)
#   <fd>.ram-window          its SHA-256 and DarwinBoot's maximum window bound. The 21 GiB-capable FD also serves 9 and 13 GiB ADTs.
# The previous FD is kept as <fd>.prev (with its stamps): the rollback when the new one does not boot.
#   tooling/firmware/build-fd.sh          JOBS (default 10); the log is out/fd/build-A-bundled.log
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd); cd "$D"
# shellcheck source=tooling/lib/portable.sh
. "$D/tooling/lib/portable.sh"
R=${UNIXNU_RESEARCH:-$D/unixnu-research}
M=$R/Mu-Silicium-piano
B=$M/Build/pianoPkg/DEBUG_CLANGPDB
FD_FILE=out/fd/piano-uefi-A-bundled.fd
mkdir -p out/fd
tooling/firmware/setup-mu.sh
ln -sfn "$R/piano-uefi-UniXNU-piano/uefi/Binaries/piano" "$M/Binaries/piano"
# out/deps/DarwinBoot is copied and patched (firmware/patches/darwinboot/) by the build itself: check the bound after it.
tooling/unixnu.sh build firmware --skip-preflight -j "${JOBS:-10}" > out/fd/build-A-bundled.log 2>&1 || { tail -20 out/fd/build-A-bundled.log; exit 1; }
grep -F '#define DARWIN_WINDOW_MAX   0x580000000ULL' out/deps/DarwinBoot/DarwinBootPkg/Driver/WindowSize.h >/dev/null \
  || { echo "DarwinBoot source lacks the 22 GiB window bound" >&2; exit 1; }
strings -a "$B/AARCH64/UniXNU.efi" | grep -F 'config: volume %s' >/dev/null \
  || { echo "UniXNU.efi lacks firmware/patches/unixnu/0001 (config: volume)" >&2; exit 1; }
python3 - "$B/AARCH64/DarwinBoot.efi" <<'EOF' || { echo "DarwinBoot.efi lacks the DarwinBoot RAM-window patch" >&2; exit 1; }
import sys
sys.exit(0 if 'taken (largest run)'.encode('utf-16-le') in open(sys.argv[1], 'rb').read() else 1)
EOF
python3 - "$B/AARCH64/BdsDxe.efi" <<'EOF' || { echo "BdsDxe.efi still contains GptEsp/AndroidBoot GUID (missing firmware/patches/0003)" >&2; exit 1; }
import sys
data = open(sys.argv[1], 'rb').read()
gpt_esp = bytes.fromhex('28732ac11ff8d211ba4b00a0c93ec93b')
android_boot = bytes.fromhex('4e1a6c2f3d8b574ca1e96d0b7f3c5a21')
if gpt_esp in data or android_boot in data:
    sys.exit(1)
EOF
if [ -f "$FD_FILE" ] && ! cmp -s "$FD_FILE" "$B/FV/SILICIUM_UEFI.fd"; then
  cp "$FD_FILE" "$FD_FILE.prev"
  for s in ram-payload-first ram-window; do
    if [ -f "$FD_FILE.$s" ]; then cp "$FD_FILE.$s" "$FD_FILE.prev.$s"; else rm -f "$FD_FILE.prev.$s"; fi
  done
fi
cp "$B/FV/SILICIUM_UEFI.fd" "$FD_FILE"
SUM=$(piano_sha256_file "$FD_FILE")
echo "$SUM" > "$FD_FILE.ram-payload-first"
echo "$SUM 0x580000000" > "$FD_FILE.ram-window"
echo "$FD_FILE: sha256 $SUM (RAM payload first; RAM window up to 22 GiB, compatible with 9/13/21 GiB ADTs)"
