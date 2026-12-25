#!/bin/bash
# Build PianoAuto's piano-rotated, native macOS's automatic display rotation agent (docs/drivers/sensors.md section 5a): the host
# tests first (package/PianoAuto/tests/run-host-tests.py: the rotation policy, the touch transform, the sensor streams, the ambient
# backlight), then the arm64e binary (cross-compiled by metal-v2/bin/darwin-a830-cc and ad-hoc signed by
# tooling/k27/sign_macho_4k.py) into out/piano-rotated with its launchd job and install script,
# ready for tooling/userland/stage.py (the staging recipe is in sensors.md section 5a). Prints the directory.
#   environment: CC / CXX (host compilers for the tests), MACOSX_MIN (deployment target, default 14.0)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
P=$D/drivers/PianoAuto; S=$D/drivers/PianoSensors; O=$D/out/piano-rotated
python3 "$P/tests/run-host-tests.py" >&2
mkdir -p "$O"
"$D/metal-v2/bin/darwin-a830-cc" -mmacosx-version-min="${MACOSX_MIN:-14.0}" -fobjc-arc -O2 -Wall -Wextra -Werror -I "$P" -I "$S" -I "$D/drivers/include" \
  "$P/daemon/piano-rotated.m" "$P/AutoRotate.c" "$S/SensorsPolicy.c" "$S/SensorsOrient.c" "$S/SensorsFixed.c" \
  -framework Foundation -framework CoreGraphics -framework IOKit -o "$O/piano-rotated"
python3 "$D/tooling/k27/sign_macho_4k.py" "$O/piano-rotated" --identifier com.unixnu.piano-rotated
cp "$P/daemon/com.unixnu.piano-rotated.plist" "$P/daemon/install-piano-rotated.sh" "$O/"
chmod 755 "$O/install-piano-rotated.sh"
python3 -c "import plistlib, sys; plistlib.loads(open(sys.argv[1], 'rb').read())" "$O/com.unixnu.piano-rotated.plist" >&2
echo "$O"
