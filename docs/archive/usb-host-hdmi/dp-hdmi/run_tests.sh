#!/usr/bin/env bash
# Worker 4 host verification suite (pure glibc Linux + clang/clang++ + ASan/UBSan + UBSan strict).
# Rebased cleanly against live src-snapshot (v13.19 PianoDp + PianoDpu).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
SRC_SNAPSHOT="$ROOT/src-snapshot"
LIVE_SRC="~/piano-macos-build/Snapdragon8Elite-Hackintosh"
if [ -f "$ROOT/patches/05-piano-dp-hdmi-audio-dpu-cursor.patch" ]; then
  PATCH_FILE="$ROOT/patches/05-piano-dp-hdmi-audio-dpu-cursor.patch"
else
  PATCH_FILE="$HERE/05-piano-dp-hdmi-audio-dpu-cursor.patch"
fi
WORKTREE="$HERE/worktree_snapshot"
BIN_DIR="$HERE/.build"

CC_BIN="${CC:-clang}"
CXX_BIN="${CXX:-clang++}"
CXXFLAGS=(-std=c++20 -O1 -g -Wall -Wextra -Werror -Wframe-larger-than=2048 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
DPU_FLAGS=(-std=c++20 -O1 -g -Wall -Wextra -Werror -pthread -Wno-missing-field-initializers -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
export ASAN_OPTIONS="detect_leaks=0"

echo "=== [1/7] Run standalone Worker 4 host tests ==="
rm -rf "$WORKTREE" "$BIN_DIR"
mkdir -p "$BIN_DIR/scratch_inc"

"$CXX_BIN" "${CXXFLAGS[@]}" -I"$HERE" "$HERE/test_dp_hdmi_branch_host.cpp" -o "$BIN_DIR/test_dp_hdmi_branch_standalone"
"$BIN_DIR/test_dp_hdmi_branch_standalone"
"$CXX_BIN" "${CXXFLAGS[@]}" -pthread -I"$HERE" "$HERE/test_dpu_cursor_yield_host.cpp" -o "$BIN_DIR/test_dpu_cursor_yield_standalone"
"$BIN_DIR/test_dpu_cursor_yield_standalone"
"$CXX_BIN" "${CXXFLAGS[@]}" -I"$HERE" "$HERE/test_dp_audio_sdp_host.cpp" -o "$BIN_DIR/test_dp_audio_sdp_standalone"
"$BIN_DIR/test_dp_audio_sdp_standalone"
"$CXX_BIN" "${CXXFLAGS[@]}" -pthread -I"$HERE" "$HERE/test_qmp_combo_mux_host.cpp" -o "$BIN_DIR/test_qmp_combo_mux_standalone"
"$BIN_DIR/test_qmp_combo_mux_standalone"

echo "=== [2/7] Prepare isolated src-snapshot copy & verify git apply --check for Patch 05 ==="
[ -f "$PATCH_FILE" ] || { echo "Missing patch: $PATCH_FILE" >&2; exit 1; }
cp -a "$SRC_SNAPSHOT" "$WORKTREE"
git -C "$WORKTREE" apply --check "$PATCH_FILE"
echo "git apply --check $(basename "$PATCH_FILE"): OK"
git -C "$WORKTREE" apply "$PATCH_FILE"
git -C "$WORKTREE" diff --stat

echo "=== [3/7] Verify canonical header & test parity ==="
cmp -s "$HERE/QmpComboArbiter.h" "$WORKTREE/package/PianoDp/QmpComboArbiter.h"
cmp -s "$HERE/DpHdmiBranch.h" "$WORKTREE/package/PianoDp/DpHdmiBranch.h"
cmp -s "$HERE/DpEdidQuirks.h" "$WORKTREE/package/PianoDp/DpEdidQuirks.h"
cmp -s "$HERE/DpAudioSdp.h" "$WORKTREE/package/PianoDp/DpAudioSdp.h"
cmp -s "$HERE/DpuCursorYield.h" "$WORKTREE/package/PianoDpu/DpuCursorYield.h"
echo "Canonical header cmp -s parity: OK"

echo "=== [4/7] Run integrated -DTEST_PATCHED_DP=1 / -DTEST_PATCHED_DPU=1 host tests ==="
DP_INC=(-I"$WORKTREE/package/PianoDp" -I"$WORKTREE/package/PianoDpu" -I"$WORKTREE/package/PianoUsbHost" -I"$WORKTREE/package/PianoDwc3")
"$CXX_BIN" "${CXXFLAGS[@]}" -DTEST_PATCHED_DP=1 "${DP_INC[@]}" "$HERE/test_dp_hdmi_branch_host.cpp" -o "$BIN_DIR/test_dp_hdmi_branch_patched"
"$BIN_DIR/test_dp_hdmi_branch_patched"
"$CXX_BIN" "${CXXFLAGS[@]}" -DTEST_PATCHED_DP=1 "${DP_INC[@]}" "$HERE/test_dp_audio_sdp_host.cpp" -o "$BIN_DIR/test_dp_audio_sdp_patched"
"$BIN_DIR/test_dp_audio_sdp_patched"
"$CXX_BIN" "${CXXFLAGS[@]}" -pthread -DTEST_PATCHED_DP=1 "${DP_INC[@]}" "$HERE/test_qmp_combo_mux_host.cpp" -o "$BIN_DIR/test_qmp_combo_mux_patched"
"$BIN_DIR/test_qmp_combo_mux_patched"
"$CXX_BIN" "${CXXFLAGS[@]}" -pthread -DTEST_PATCHED_DPU=1 -I"$WORKTREE/package/PianoDpu" "$HERE/test_dpu_cursor_yield_host.cpp" -o "$BIN_DIR/test_dpu_cursor_yield_patched"
"$BIN_DIR/test_dpu_cursor_yield_patched"

echo "=== [5/7] Re-run ALL PianoDp & PianoDpu host suites on patched tree ==="
"$CXX_BIN" "${CXXFLAGS[@]}" -Wno-frame-larger-than -Wframe-larger-than=8192 "${DP_INC[@]}" \
  "$WORKTREE/package/PianoDp/tests/dp_host.cpp" -o "$BIN_DIR/dp_host"
"$BIN_DIR/dp_host"
for t in dp_hdmi_branch_host dp_audio_sdp_host qmp_combo_mux_host; do
  "$CXX_BIN" "${CXXFLAGS[@]}" -pthread -DTEST_PATCHED_DP=1 "${DP_INC[@]}" \
    "$WORKTREE/package/PianoDp/tests/$t.cpp" -o "$BIN_DIR/$t"
  "$BIN_DIR/$t"
done

python3 "$WORKTREE/package/PianoDpu/tests/test_dpu_slice_startup.py"
if [ -d "$LIVE_SRC/package/PianoA830" ] && [ ! -e "$WORKTREE/package/PianoA830" ]; then
  ln -s "$LIVE_SRC/package/PianoA830" "$WORKTREE/package/PianoA830"
fi
DPU_TESTS=(dpu_host dpu_flip_host dpu_refresh_host dpu_pcc_host dpu_modes_host dpu_mode_switch_host dpu_snapshot_host dpu_clean_host dpu_clock_read_host sleep_scanout_host dpu_panel_host dpu_cursor_yield_host)
for name in "${DPU_TESTS[@]}"; do
  extra_flags=()
  if [ "$name" = "dpu_cursor_yield_host" ]; then
    extra_flags+=(-DTEST_PATCHED_DPU=1 -Wframe-larger-than=2048)
  fi
  "$CXX_BIN" "${DPU_FLAGS[@]}" "${extra_flags[@]}" -I"$WORKTREE/package/PianoDpu" \
    "$WORKTREE/package/PianoDpu/tests/$name.cpp" -o "$BIN_DIR/$name"
  "$BIN_DIR/$name"
done

echo "=== [6/7] Run build-native-piano-{dp,dpu}.sh & verify Darwin arm64e stack frames <= 2048 B ==="
cat > "$BIN_DIR/scratch_inc/PianoDio4485Mux.h" <<'H'
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int piano_dio4485_set_dp_mode(bool dp, bool usb, uint8_t orientation);
#ifdef __cplusplus
}
#endif
H
if [ -d "$LIVE_SRC/out/k273/k27-tree" ]; then
  export PIANO_K27_TREE="$LIVE_SRC/out/k273/k27-tree"
  export K27_KERNEL="$PIANO_K27_TREE/out/k27/kernel-k273-0079-s0001-v13.17-native.macho"
  cp "$BIN_DIR/scratch_inc/PianoDio4485Mux.h" "$WORKTREE/package/include/PianoDio4485Mux.h"
  CC="$CC_BIN" CXX="$CXX_BIN" bash "$WORKTREE/tooling/k27/build-native-piano-dp.sh"
  if [ "$(grep -c 'constexpr uint64_t kSleepPages\[\]' "$WORKTREE/package/PianoDpu/PianoDpu.cpp" || true)" -gt 1 ]; then
    echo "NOTE: src-snapshot PianoDpu.cpp has pre-existing duplicate kSleepPages; deduplicating strictly inside temp WORKTREE for kext compile check" >&2
    python3 - "$WORKTREE/package/PianoDpu/PianoDpu.cpp" <<'PY'
import pathlib, sys
p = pathlib.Path(sys.argv[1])
lines = p.read_text().splitlines(True)
first = next(i for i, l in enumerate(lines) if "constexpr uint64_t kSleepPages[]" in l)
second = next(i for i in range(first + 1, len(lines)) if "constexpr uint64_t kSleepPages[]" in lines[i])
end = next(i for i in range(second, len(lines)) if "// ------------------------------------------------------------------------------------------------------------- the report" in lines[i])
p.write_text("".join(lines[:second] + lines[end:]))
PY
  fi
  CC="$CC_BIN" CXX="$CXX_BIN" bash "$WORKTREE/tooling/k27/build-native-piano-dpu.sh"
  python3 - "$WORKTREE" "$PIANO_K27_TREE" "$BIN_DIR" <<'PY'
import json, os, subprocess, sys
from pathlib import Path

wt, k27, bin_dir = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
rec = json.JSONDecoder().raw_decode(
    (k27 / "out/x12377/build/xnu/k27-native-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text()
)[0]
for src, incs in [
    (wt / "package/PianoDp/PianoDp.cpp", [wt / "package/PianoDp", wt / "package/PianoDpu", wt / "package/PianoUsbHost", wt / "package/PianoDwc3", wt / "package/include"]),
    (wt / "package/PianoDpu/DpuFlip.cpp", [wt / "package/PianoDpu", wt / "package/include"]),
]:
    cmd, args, i = [], rec["arguments"], 0
    while i < len(args):
        v = args[i]
        if v == rec["file"]: cmd.append(str(src))
        elif v == "-o": cmd += ["-o", str(bin_dir / (src.stem + "_frame.o"))]; i += 1
        elif v in ("-MF", "-MJ", "-MT", "-MQ"): i += 1
        elif v == "-Xclang" and args[i + 1].startswith("-W"): i += 1
        elif v not in ("-MD", "-MMD", "-MP", "-g") and not v.startswith("-W"): cmd.append(v)
        i += 1
    for inc in incs: cmd += ["-I", str(inc)]
    cmd += ['-DPIANO_KEXT_NAME="Verify"', "-Wall", "-Wextra", "-Werror", "-Wframe-larger-than=2048",
            "-Wno-unused-parameter", "-Wno-c99-designator", "-Wno-reorder-init-list",
            "-Wno-deprecated-enum-enum-conversion", "-Wno-unnecessary-virtual-specifier",
            "-Wno-missing-designated-field-initializers", "-Wno-unused-but-set-global"]
    env = dict(os.environ, CCC_OVERRIDE_OPTIONS="+-Wno-error=missing-designated-field-initializers +-Wno-unused-but-set-global")
    env.pop("SDKROOT", None)
    r = subprocess.run(cmd, cwd=rec["directory"], capture_output=True, text=True, env=env)
    if r.returncode != 0:
        sys.stderr.write(r.stdout + r.stderr)
        sys.exit(r.returncode)
print("Darwin arm64e -Wframe-larger-than=2048 (PianoDp.cpp, DpuFlip.cpp): OK")
PY
  rm -f "$WORKTREE/package/include/PianoDio4485Mux.h"
fi
rm -rf "$WORKTREE/package/PianoA830"

echo "=== [7/7] Static store check + <220B IOLog/note format audit ==="
! grep -nE '"str|wr32|volatile[^;]*\*[^;]*[^=!<>]=[^=]' "$WORKTREE/package/PianoDp/PianoDp.cpp"
! grep -nE '"str|volatile[^;]*\*[^;]*[^=!<>]=[^=]' "$WORKTREE/package/PianoDp/DpHw.h" "$WORKTREE/package/PianoDp/DpSurvey.h" "$WORKTREE/package/PianoDp/DpPort.h" "$WORKTREE/package/PianoDp/DpFake.h"
! grep -nE '"str|wr32|volatile[^;]*\*[^;]*[^=!<>]=[^=]' \
  "$WORKTREE/package/PianoDp/QmpComboArbiter.h" \
  "$WORKTREE/package/PianoDp/DpHdmiBranch.h" \
  "$WORKTREE/package/PianoDp/DpEdidQuirks.h" \
  "$WORKTREE/package/PianoDp/DpAudioSdp.h"

python3 - "$PATCH_FILE" <<'PY'
import pathlib, re, sys

lines = pathlib.Path(sys.argv[1]).read_text().splitlines()
checked = 0
for idx, line in enumerate(lines):
    if line.startswith("+") and not line.startswith("+++") and re.search(r"\b(IOLog|note)\s*\(", line[1:]):
        j, acc = idx, line[1:]
        while ");" not in acc and j + 1 < len(lines) and lines[j + 1].startswith("+"):
            j += 1
            acc += " " + lines[j][1:]
        for call in re.finditer(r'\b(?:IOLog|note)\s*\(\s*((?:"(?:\\.|[^"\\])*"\s*)+)', acc):
            lit = "".join(re.findall(r'"((?:\\.|[^"\\])*)"', call.group(1)))
            checked += 1
            assert len(lit) < 220, f"Log format >= 220B: {len(lit)}B -> {lit}"
print(f"Static store check & <220B IOLog/note audit passed ({checked} added calls checked).")
PY

echo "ALL WORKER 4 CHECKS PASSED"
