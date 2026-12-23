#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

CDPATH='' cd -- "$(dirname -- "$0")/../../.."
source scripts/ci/host-test-jobs.sh
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/piano-video-host.XXXXXX")
trap 'rm -r -- "$build_dir"' EXIT

checks=(-O1 -g -Wall -Wextra -Werror '-fsanitize=address,undefined' -fno-sanitize-recover=all)
host_cflags=()
host_libs=()
if [ "$(uname -s)" != Darwin ]; then
  host_cflags=(-I drivers/include/linux-host)
  host_libs=(-lcrypto)
fi
export ASAN_OPTIONS="${ASAN_OPTIONS:-halt_on_error=1:detect_leaks=0}"
export UBSAN_OPTIONS="halt_on_error=1${UBSAN_OPTIONS:+:$UBSAN_OPTIONS}"

run_video_test() {
  local test=$1
  case $test in
    bringup_host)
      "${CC:-cc}" -std=c11 "${checks[@]}" -c drivers/PianoVideo/QcomMdt.c -o "$build_dir/QcomMdt.o"
      "${CXX:-c++}" -std=c++20 "${checks[@]}" ${host_cflags[@]+"${host_cflags[@]}"} -I drivers/PianoVideo -I drivers/PianoVideo/vt -I drivers/include \
        drivers/PianoVideo/tests/bringup_host.cpp "$build_dir/QcomMdt.o" ${host_libs[@]+"${host_libs[@]}"} -o "$build_dir/bringup_host"
      VIDEO_HOST_FW='' "$build_dir/bringup_host"
      ;;
    vt_enc_host_session)
      local stubs="$build_dir/enc_stubs"
      mkdir -p "$stubs/IOKit" "$stubs/kern" "$stubs/pexpert"
      for h in IOKit/IOLib.h IOKit/IOService.h IOKit/IOUserClient.h IOKit/IOMemoryDescriptor.h kern/task.h kern/thread.h kern/clock.h pexpert/pexpert.h; do
        echo '#include "EncHostFixture.h"' > "$stubs/$h"
      done
      "${CXX:-c++}" -std=c++20 "${checks[@]}" ${host_cflags[@]+"${host_cflags[@]}"} -I "$stubs" -I drivers/PianoVideo/tests \
        -I drivers/PianoVideo -I drivers/PianoVideo/vt -I drivers/include \
        drivers/PianoVideo/tests/vt_enc_host_session.cpp drivers/PianoVideo/vt/PianoVideoVTEncHost.cpp \
        -lpthread ${host_libs[@]+"${host_libs[@]}"} -o "$build_dir/vt_enc_host_session"
      "$build_dir/vt_enc_host_session"
      ;;
    fixture_host)
      python3 drivers/PianoVideo/tests/fixture_host.py
      ;;
    enc_stream_check)
      python3 drivers/PianoVideo/tests/enc_stream_check.py --self-test
      ;;
    vt_serializer_host)
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -Wno-deprecated-declarations \
        drivers/PianoVideo/tests/vt_serializer_host.mm -framework Foundation -framework CoreFoundation -framework CoreMedia \
        -framework CoreVideo -framework VideoToolbox -o "$build_dir/vt_serializer_host"
      "$build_dir/vt_serializer_host"
      ;;
    vt_enc_serializer_host)
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -Wno-deprecated-declarations \
        drivers/PianoVideo/tests/vt_enc_serializer_host.mm -framework Foundation -framework CoreFoundation -framework CoreMedia \
        -framework CoreVideo -framework VideoToolbox -o "$build_dir/vt_enc_serializer_host"
      "$build_dir/vt_enc_serializer_host"
      ;;
    *)
      "${CXX:-c++}" -std=c++20 "${checks[@]}" ${host_cflags[@]+"${host_cflags[@]}"} -I drivers/PianoVideo -I drivers/PianoVideo/vt -I drivers/include \
        "drivers/PianoVideo/tests/$test.cpp" ${host_libs[@]+"${host_libs[@]}"} -o "$build_dir/$test"
      "$build_dir/$test"
      if [ "$test" = hevc_host ]; then
        # The owned v9 HEVC fixtures are not committed (OSS hygiene) and ffprobe is a host tool: run the
        # file check only when both are present, so a clean clone skips it with a note instead of failing.
        if [ -f drivers/PianoVideo/tests/fixtures/v9/main10-1080.mp4 ] && [ -f drivers/PianoVideo/tests/fixtures/v9/main8-1080.mp4 ] && command -v ffprobe >/dev/null 2>&1; then
          python3 drivers/PianoVideo/tests/hevc_files_host.py --host "$build_dir/hevc_host" \
            drivers/PianoVideo/tests/fixtures/v9/main10-1080.mp4 drivers/PianoVideo/tests/fixtures/v9/main8-1080.mp4
        else
          echo "PianoVideo: optional v9 HEVC .mp4 fixtures or ffprobe absent; skipping hevc_files_host.py" >&2
        fi
      fi
      ;;
  esac
}

tests=(bringup_host direct_host stream_host session_host video_host geometry_host hevc_host hevc_random_access_host
       enc_host vt_enc_host vt_enc_host_session vt_encode_e2_contract_host enc_stream_check fixture_host
       vt_host vt_surface_host vt_sync_host vt_contract_host vt_cancel_host)
if [ "$(uname -s)" = Darwin ]; then
  tests+=(vt_serializer_host vt_enc_serializer_host)
fi
run_host_jobs "$build_dir" run_video_test "${tests[@]}"
