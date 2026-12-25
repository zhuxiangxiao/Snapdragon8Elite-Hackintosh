#!/bin/bash
# One command after a NativeUfs/NativeRamBlock or k27 change: native kexts -> KC, the ADT -> the macOS RAM image (FD A) in out/ram, and the
# loop's dump image in out/ram-dump (the same with piano-reset-after=1: it only lets our UEFI read the previous run's log).
set -euo pipefail
# The kext name list is split on whitespace, with pathname expansion disabled.
set -f
D=$(cd "$(dirname "$0")/../.." && pwd); cd "$D"
# shellcheck source=tooling/lib/portable.sh
. "$D/tooling/lib/portable.sh"
# shellcheck source=tooling/k27/k27-tree.sh
. "$D/tooling/k27/k27-tree.sh"; K=$PIANO_K27_TREE
mkdir -p out/k27
LIST=$(awk '{sub(/#.*/, ""); if (NF) print $1}' "${PIANO_KEXT_LIST:-configs/k27-native-kexts.txt}")
LIST=${LIST//$'\n'/ }
# PIANO_BASE_SEED / PIANO_BASE_TRUST: the OS line's Data seed and trust cache the stages start from (default out/inputs/: the 27.0.1
# line's; the 27.3 line's are made by tooling/k273/, docs/k273-line.md).
BASE_SEED=${PIANO_BASE_SEED:-out/inputs/scratch-data.img}
BASE_TRUST=${PIANO_BASE_TRUST:-out/inputs/kernel.macho.trustcache}
# PIANO_USBHOST_STACK=1: Apple's USB host stack in the collection for PianoUsbHost level 6 (docs/drivers/usb-host.md H6, path A1):
# PianoUsbHostStandIn (the seven Apple SoC kexts the stack reaches) and the codeless PianoUsbHostStack (its libraries keep AppleUSBXHCI,
# IOUSBHostFamily, the hub, HID, mass storage and USB Ethernet; AppleUSBXHCI's personality on PianoUsbHostNub; the stack's IOResources
# personalities behind the gate resource PianoUsbHostStack, which only piano-usbhost=6 publishes), ARMPlatformStandIn with
# AppleARMPlatform's cable keys. The stack's kexts keep their collection addresses, which leaves no __DATA_CONST gap for PianoTouch
# (485 KiB) after PianoA830 (it links first: PianoTouch imports its lock word) with first-fit placement, so PIANO_USBHOST_STACK_DROP
# (default PianoTouch: inert without piano-touch=N) is left out; with patches/k27-kc/0001 in the k27 tree's KC builder (best-fit
# placement, docs/kc-space.md) it fits, and the default is to drop nothing. Checked after the link: tooling/k27/check-usbhost-stack.py.
# PIANO_USBHOST_A2=1 (docs/drivers/usb-host.md §5.4, path A2) implies the stack and replaces A1's codeless personality with our own
# subclass PianoXhciHost (three overrides of the collection's AppleUSBXHCI; it carries the stack's libraries and the gate, so the
# codeless bundle loses its personality: PianoUsbHostStackA2). Exactly one automatic client on the nub either way
# (check-usbhost-stack.py refuses two). The A2 subclass is matched by piano-usbhost=6 piano-usbhost-a2=1.
# PIANO_KEXT_PROFILE=usbhost-a2 (U1, the first attended real-device USB host session; default: no profile, the list as it is): PIANO_USBHOST_A2=1
# on the WHOLE list (nothing dropped: PianoTouch, PianoCamera and PianoDp stay), i.e. the list's kexts + PianoUsbHostStackA2 +
# PianoXhciHost. The stack bundle's libraries bring Apple's hub (AppleUSBHub), composite, HID (IOUSBHostHIDDevice), mass-storage
# (IOUSBMassStorageDriver + the SCSI/storage families) and USB-Ethernet class drivers, their boot personalities behind the gate resource
# PianoUsbHostStack, which only PianoUsbHost's handoff 6 publishes: inert without piano-usbhost=4 piano-usbhost-handoff=6.
case ${PIANO_KEXT_PROFILE:-} in
  ''|none) ;;
  usbhost-a2) PIANO_USBHOST_A2=1; PIANO_USBHOST_STACK_DROP=; echo "PIANO_KEXT_PROFILE=usbhost-a2: the A2 USB host stack on the whole list" >&2 ;;
  *) echo "PIANO_KEXT_PROFILE=$PIANO_KEXT_PROFILE: unknown (usbhost-a2, none, or unset)" >&2; exit 1 ;;
esac
# PIANO_PROFILE: the public boot profile TOML (build-ram-images.py --profile, read from the
# environment). Validate it here so a bad path fails before the kext chain, not inside the
# image build.
if [ -n "${PIANO_PROFILE:-}" ]; then
  [ -f "$PIANO_PROFILE" ] || { echo "Error: PIANO_PROFILE=$PIANO_PROFILE is not a file (e.g. configs/profiles/piano-120hz-v2.toml)" >&2; exit 1; }
fi
# PIANO_KC_ONLY=1: stop after the collection and its checks (out/k27/kc-k27-native.bin, build-kc.log); no seed staging, no image. For
# host checks of a kext list (e.g. a profile) without a boot image.
KC_ONLY=${PIANO_KC_ONLY:-0}
if [ "${PIANO_USBHOST_A2:-0}" = 1 ]; then
  export PIANO_USBHOST_A2
  PIANO_USBHOST_STACK=1
fi
if [ "${PIANO_USBHOST_STACK:-0}" = 1 ]; then
  export PIANO_USBHOST_STACK
  DROP_DEFAULT=PianoTouch
  if grep -q KC_NATIVE_PLACEMENT "$K/scripts/kc-build.py" && [ "${KC_NATIVE_PLACEMENT:-best-fit}" = best-fit ]; then DROP_DEFAULT=; fi
  KEPT=
  for k in $LIST; do case " ${PIANO_USBHOST_STACK_DROP-$DROP_DEFAULT} " in *" $k "*) echo "PIANO_USBHOST_STACK=1: $k left out" >&2 ;; *) KEPT="$KEPT $k" ;; esac; done
  if [ "${PIANO_USBHOST_A2:-0}" = 1 ]; then
    LIST="$KEPT PianoUsbHostStackA2 PianoXhciHost"
  else
    LIST="$KEPT PianoUsbHostStack"
  fi
fi
BT_STACK_CHECK=0
for k in $LIST; do   # the kexts' objects: tooling/k27/build-native-<name>.sh
  [ "$k" != PianoBluetooth ] || BT_STACK_CHECK=1
  case $k in PianoUsbHostStack|PianoUsbHostStackA2) continue ;; esac   # codeless (a plist entry only): nothing to build
  case $k in ARMPlatformStandIn) b=standin ;; NativeUfs) b=ufs ;; NativeRamBlock) b=ram-block ;; NativeGopDisplay) b=gop-display ;; PianoDwc3) b=piano-dwc3 ;; PianoInput) b=piano-input ;; PianoNullEthernet) b=null-ethernet ;; PianoPower) b=piano-power ;; NativeSoftGpu) b=soft-gpu ;; PianoA830) b=piano-a830 ;; PianoBacklight) b=piano-backlight ;; PianoKeyboard) b=piano-keyboard ;; PianoWifi) b=piano-wifi ;; PianoWifiEthernet) b=piano-wifi-ethernet ;; PianoAudio) b=piano-audio ;; PianoTouch) b=piano-touch ;; PianoThermal) b=piano-thermal ;; PianoUsbHost) b=piano-usbhost ;; PianoDpu) b=piano-dpu ;; PianoDp) b=piano-dp ;; PianoVideo) b=piano-video ;; PianoCdsp) b=piano-cdsp ;; PianoTorch) b=piano-torch ;; PianoIR) b=piano-ir ;; PianoCamera) b=piano-camera ;; PianoSensors) b=piano-sensors ;; PianoBluetooth) b=piano-bluetooth ;; PianoPolicy) b=piano-policy ;; PianoUsbHostStandIn) b=usbhost-standin ;; PianoXhciHost) b=piano-xhcihost ;; SoftwareAES) b=software-aes ;; *) b= ;; esac
  [ -n "$b" ] || { echo "no build script for $k" >&2; exit 1; }
  tooling/k27/build-native-$b.sh > "out/k27/build-native-$b.log" 2>&1 || { tail -20 "out/k27/build-native-$b.log" >&2; exit 1; }
done
# PIANO_STOP_AFTER=kexts: the kexts' objects only (out/native-kexts; CI's tooling/ci/build-kexts.sh), no collection, ADT or image.
if [ "${PIANO_STOP_AFTER:-}" = kexts ]; then echo "kexts built (out/native-kexts), PIANO_STOP_AFTER=kexts"; exit 0; fi
# A descriptor of a kext the list already links (e.g. PIANO_EXTRA_KEXTS=.../PianoA830.json from before PianoA830 was listed) is not
# linked twice.
EXTRA=${PIANO_EXTRA_KEXTS:-}
EXTRA_PATHS=()
if [ -f "$EXTRA" ]; then
  EXTRA_PATHS=("$EXTRA")
else
  read -r -a EXTRA_PATHS <<< "${EXTRA//$'\n'/ }"
fi
EXTRA_NATIVE=()
for e in ${EXTRA_PATHS[@]+"${EXTRA_PATHS[@]}"}; do
  name=${e##*/}
  name=${name%.json}
  case " $LIST " in
    *" $name "*) echo "PIANO_EXTRA_KEXTS: $name is in the kext list already" >&2; continue ;;
  esac
  case $e in /*) ;; *) e=$D/$e ;; esac
  EXTRA_NATIVE+=("$e")
done
# PIANO_GPU=N (default 0): piano-gpu=N and piano-gpu-delay=${PIANO_GPU_DELAY:-20} in the images' arguments (docs/drivers/gpu.md §6).
# PianoA830 is in the kext list and inert without them. A GPU session also needs the NativeAdrenoMetal plugin in the Data seed (the
# userspace side's staging) and NativeSoftGpu out of the list; while the default seed lacks the plugin this default stays 0 (an
# accelerator whose MetalPluginName bundle is missing sends WindowServer back into the crash loop of the VM-era stub).
if [ "${PIANO_GPU:-0}" != 0 ]; then
  export PIANO_EXTRA_ARGS="piano-gpu=$PIANO_GPU piano-gpu-delay=${PIANO_GPU_DELAY:-20} ${PIANO_EXTRA_ARGS:-}"
fi
if [ "$KC_ONLY" != 1 ]; then
# PIANO_VMM_PRESENT=0|1: the ADT's /defaults vmm-present for this build (else configs/k27-adt.toml's; docs/drivers/soft-metal.md §9).
# PIANO_SENSOR_PACK=PACK (docs/drivers/sensors.md §5b): the RAM images carry this unit's sensor pack for PianoSensors (DarwinBoot's
# addon slot, build-ram-images.py); their ADT then has the GpuAddon slot and is made as out/adt/piano-k27-addon.adt, so the ADT an ESP
# takes (out/adt/piano-k27.adt) never has it (build-esp.py refuses one that does).
ADT_OUT=out/adt/piano-k27.adt
if [ -n "${PIANO_SENSOR_PACK:-}" ]; then ADT_OUT=out/adt/piano-k27-addon.adt; export PIANO_SENSOR_PACK; fi
# PIANO_RAM_WINDOW=BYTES: XNU's RAM window for this build (else configs/k27-adt.toml's owned_memory_size, 13 GiB less 2 MiB, which
# needs an FD with firmware/patches/darwinboot/0001: tooling/firmware/build-fd.sh; 0x200000000 for an older FD).
# PIANO_MEM_MODE=adopted (or piano-mem-mode=adopted in PIANO_EXTRA_ARGS): the 22 GiB HOB-FDT
# memory-adoption ADT the reference hardware runs (build-all-linux.sh defaults PIANO_MEM_MODE=adopted).
MEM_ADOPTION_FLAG=
if [ "${PIANO_MEM_MODE:-}" = adopted ]; then MEM_ADOPTION_FLAG=1; fi
case " ${PIANO_EXTRA_ARGS:-} " in *piano-mem-mode=adopted*) MEM_ADOPTION_FLAG=1 ;; esac
python3 tooling/adt/make-piano-adt.py "$ADT_OUT" --unique-chip-id "${UNIQUE_CHIP_ID:-47554e5941480001}" --data --trust \
  ${PIANO_SENSOR_PACK:+--addon} ${PIANO_VMM_PRESENT:+--vmm-present "$PIANO_VMM_PRESENT"} ${PIANO_RAM_WINDOW:+--ram-window "$PIANO_RAM_WINDOW"} ${MEM_ADOPTION_FLAG:+--memory-adoption} > /dev/null
# PIANO_IDENTITY=vma2|piano|k114c (docs/identity.md): the machine identity of this build's images. vma2 (the default) is
# configs/k27-adt.toml's VirtualMac2,1; another is configs/k27-identity/NAME.toml applied by tooling/adt/set-identity.py to a copy,
# out/adt/piano-k27-id-NAME.adt (the images in out/ram take it), so out/adt/piano-k27.adt, the one an ESP takes, keeps vma2
# (build-esp.py also refuses an ADT with an identity mark unless PIANO_IDENTITY_INSTALL=1).
if [ "${PIANO_IDENTITY:-vma2}" != vma2 ]; then
  ID_ADT=out/adt/piano-k27-id-$PIANO_IDENTITY.adt
  [ -z "${PIANO_SENSOR_PACK:-}" ] || ID_ADT=out/adt/piano-k27-addon-id-$PIANO_IDENTITY.adt
  python3 tooling/adt/set-identity.py "$ADT_OUT" "$ID_ADT" --identity "$PIANO_IDENTITY" | head -1
  ADT_OUT=$ID_ADT
fi
# The software Metal path (docs/drivers/soft-metal.md): when NativeSoftGpu is linked (the list or PIANO_EXTRA_KEXTS; PIANO_SOFT_METAL=0
# leaves this out, =1 forces it), NativeSoftMetal.bundle is built and staged into a copy of the Data seed and the trust cache via
# tooling/userland/stage.py --gpu-bundle (out/soft-metal), which the image then takes unless PIANO_SEED / PIANO_TRUST name others.
SOFT_METAL=${PIANO_SOFT_METAL:-}
if [ -z "$SOFT_METAL" ]; then
  case " $LIST ${PIANO_EXTRA_KEXTS:-} " in *NativeSoftGpu*) SOFT_METAL=1 ;; *) SOFT_METAL=0 ;; esac
fi
if [ "$SOFT_METAL" = 1 ]; then
  tooling/k27/build-soft-metal-plugin.sh > out/k27/build-soft-metal-plugin.log 2>&1 || { grep -E "error" out/k27/build-soft-metal-plugin.log | head; exit 1; }
  STAMP=$( { piano_sha256_lines "$BASE_SEED" "$BASE_TRUST" tooling/userland/stage.py tooling/k27/trust_helpers.py
             while IFS= read -r f; do piano_sha256_lines "$f"; done < <(find out/soft-metal/NativeSoftMetal.bundle -type f | sort)
             echo "rt ${PIANO_REDUCE_TRANSPARENCY:-1}"; } | piano_sha256_stdin | cut -c1-16)
  if [ "$(cat out/soft-metal/stamp 2>/dev/null)" != "$STAMP" ] || [ ! -f out/soft-metal/scratch-data.img ]; then
    python3 tooling/userland/stage.py --seed "$BASE_SEED" --trust "$BASE_TRUST" --out out/soft-metal \
      --gpu-bundle out/soft-metal/NativeSoftMetal.bundle > out/k27/stage-soft-metal.log 2>&1 \
      || { tail -10 out/k27/stage-soft-metal.log; exit 1; }
    echo "$STAMP" > out/soft-metal/stamp
  fi
  PIANO_SEED=${PIANO_SEED:-out/soft-metal/scratch-data.img}
  PIANO_TRUST=${PIANO_TRUST:-out/soft-metal/kernel.macho.trustcache}
fi
# The A830 GPU path (docs/drivers/gpu-userspace.md): when PianoA830 is linked (the list or PIANO_EXTRA_KEXTS; PIANO_A830_METAL=0
# leaves this out, =1 forces it), a Metal plugin bundle is staged into a copy of the Data seed and the trust cache
# (out/turnip-a830/stage), which the image then takes unless PIANO_SEED / PIANO_TRUST name others; redone only when its inputs
# change (out/turnip-a830/stage/stamp). The bundle is either PIANO_METAL_V2_BUNDLE — the F1 NativeAdrenoMetalV2.bundle from
# metal-v2/build-bundle-f1-a830-debian.sh, the cross-built path that needs no VM-era tree — or, for backward compatibility,
# the VM's NativeAdrenoMetal.bundle with Turnip rebuilt on Adreno830's ABI v2 (tooling/metal/build-turnip-a830.sh, whose
# Mesa work tree $TURNIP_TREE/.cache/mesa-work must be present).
# PIANO_A830_TU_DEBUG (default sysmem: no GMEM for the first bring-up) is staged as /private/var/ngpu/debug/tu-debug, Turnip's
# TU_DEBUG in every Metal process without one; PIANO_A830_TU_DEBUG= stages none. NativeSoftGpu and PianoA830 are exclusive: Metal
# takes the first accelerator it finds, and SkyLight the first device's port.
A830_METAL=${PIANO_A830_METAL:-}
if [ -z "$A830_METAL" ]; then
  case " $LIST ${PIANO_EXTRA_KEXTS:-} " in *PianoA830*) A830_METAL=1 ;; *) A830_METAL=0 ;; esac
fi
if [ "$A830_METAL" = 1 ]; then
  case "$SOFT_METAL $LIST ${PIANO_EXTRA_KEXTS:-} " in 1*|*NativeSoftGpu*)
    echo "NativeSoftGpu (or PIANO_SOFT_METAL=1) and PianoA830 together: Metal takes the first accelerator; leave NativeSoftGpu out" >&2
    exit 1 ;; esac
  # Bundle selection: PIANO_METAL_V2_BUNDLE (F1, cross-built) stages directly; otherwise the
  # legacy Turnip tree is rebuilt. Neither present -> one actionable error naming both options
  # instead of a cryptic miss deep inside the Turnip build.
  if [ -z "${PIANO_METAL_V2_BUNDLE:-}" ] && [ -d "$D/metal-v2/build-bundle/NativeAdrenoMetalV2.bundle" ]; then
    PIANO_METAL_V2_BUNDLE="$D/metal-v2/build-bundle/NativeAdrenoMetalV2.bundle"
  fi
  if [ -n "${PIANO_METAL_V2_BUNDLE:-}" ]; then
    A830_BUNDLE=$PIANO_METAL_V2_BUNDLE
    [ -d "$A830_BUNDLE" ] || {
      echo "Error: PIANO_METAL_V2_BUNDLE=$A830_BUNDLE is not a directory." >&2
      echo "  Build it with metal-v2/build-bundle-f1-a830-debian.sh (output:" >&2
      echo "  metal-v2/build-bundle/NativeAdrenoMetalV2.bundle) and point there." >&2
      exit 1
    }
  else
    TURNIP_TREE=${TURNIP_TREE:-$(dirname "$K")/UniXNU-turnip}   # the same default the Turnip script resolves
    [ -f "$TURNIP_TREE/.cache/mesa-work/meson.build" ] || {
      {
        echo "Error: the A830 Metal path needs a plugin bundle and neither input is present:"
        echo "  - F1 Native Metal V2 (preferred on Linux): build with"
        echo "    metal-v2/build-bundle-f1-a830-debian.sh, then"
        echo "    PIANO_METAL_V2_BUNDLE=$D/metal-v2/build-bundle/NativeAdrenoMetalV2.bundle $0"
        echo "  - or the VM-era Turnip tree at $TURNIP_TREE (set TURNIP_TREE) with"
        echo "    .cache/mesa-work present."
      } >&2
      exit 1
    }
    tooling/metal/build-turnip-a830.sh > out/k27/build-turnip-a830.log 2>&1 \
      || { grep -E "error|FAILED|^no |not ABI" out/k27/build-turnip-a830.log | head; exit 1; }
    A830_BUNDLE=out/turnip-a830/NativeAdrenoMetal.bundle
  fi
  if [ -n "${PIANO_SEED:-}" ] && [ -n "${PIANO_TRUST:-}" ]; then
    echo "A830 seed restaging skipped: PIANO_SEED + PIANO_TRUST explicitly provided (the image takes them as-is)"
  else
    mkdir -p out/turnip-a830
    A830_TU_DEBUG=${PIANO_A830_TU_DEBUG-sysmem}
    STAMP=$( { piano_sha256_lines "$BASE_SEED" "$BASE_TRUST" tooling/userland/stage.py tooling/k27/trust_helpers.py
               echo "bundle $A830_BUNDLE"
               while IFS= read -r f; do piano_sha256_lines "$f"; done < <(find "$A830_BUNDLE" -type f | sort)
               echo "tu-debug $A830_TU_DEBUG"; } | piano_sha256_stdin | cut -c1-16)
    if [ "$(cat out/turnip-a830/stage/stamp 2>/dev/null)" != "$STAMP" ] || [ ! -f out/turnip-a830/stage/scratch-data.img ]; then
      python3 tooling/userland/stage.py --seed "$BASE_SEED" --trust "$BASE_TRUST" --out out/turnip-a830/stage \
        --gpu-bundle "$A830_BUNDLE" \
        > out/k27/stage-turnip-a830.log 2>&1 || { tail -10 out/k27/stage-turnip-a830.log; exit 1; }
      echo "$STAMP" > out/turnip-a830/stage/stamp
    fi
    PIANO_SEED=${PIANO_SEED:-out/turnip-a830/stage/scratch-data.img}
    PIANO_TRUST=${PIANO_TRUST:-out/turnip-a830/stage/kernel.macho.trustcache}
  fi
fi
fi
# The descriptors with their objects' absolute place (@OUT@ = this repository's out/), plus PIANO_EXTRA_KEXTS (JSON paths) for a test.
mkdir -p out/k27/kext
# Escape the path for a JSON string, then for the sed replacement.
OUT_JSON=$(python3 -c 'import json, sys; print(json.dumps(sys.argv[1])[1:-1])' "$D/out")
OUT_SED=$(printf '%s' "$OUT_JSON" | sed 's/[\\&#]/\\&/g')
DESCRIPTORS=()
for k in $LIST; do sed "s#@OUT@#$OUT_SED#g" "tooling/k27/kext/$k.json" > "out/k27/kext/$k.json"; DESCRIPTORS+=("$D/out/k27/kext/$k.json"); done
# When an explicit USB host profile owns the shared consumer libraries, retain
# its original personalities and gate checks. Bluetooth owns only its Family.
if [ "${PIANO_USBHOST_STACK:-0}" = 1 ]; then
  python3 - out/k27/kext/PianoBluetooth.json <<'PY'
import json, sys
from pathlib import Path
p = Path(sys.argv[1])
if p.is_file():
    d = json.loads(p.read_text())
    d['patch_personalities'] = {k: v for k, v in d.get('patch_personalities', {}).items()
                              if k == 'com.apple.iokit.IOBluetoothFamily'}
    p.write_text(json.dumps(d, indent=2) + '\n')
PY
fi
LINK_KC_BASE=${KC_BASE:-}
if [ "${PIANO_USBHOST_A2:-0}" = 1 ]; then
  IR0_SRC=${KC_BASE:-$D/out/inputs/k273/kc/kc273-mac17j.bin}
  if [ -f "$IR0_SRC" ]; then
    IR0_OUT="$D/out/k27/kc-base-ir0.bin"
    python3 "$D/tooling/k27/gen-xhci-abi.py" --kc "$IR0_SRC" --k27-tree "$K" --out "$D/data/usb-xhci/abi-26C5035r-mac17j.json"
    python3 "$D/tooling/k27/xhci-abi.py" route-ir0 "$IR0_SRC" --out "$IR0_OUT" > out/k27/xhci-route-ir0.log 2>&1 || { tail -10 out/k27/xhci-route-ir0.log >&2; exit 1; }
    LINK_KC_BASE="$IR0_OUT"
  fi
fi
KC_BASE="$LINK_KC_BASE" NATIVE='' tooling/kc/build-kc-k27.sh "${K27_KERNEL:-$K/out/k27/kernel-k27-${K27_TREE_TOP:-0066}-native.macho}" out/k27/kc-k27-native.bin \
  ${DESCRIPTORS[@]+"${DESCRIPTORS[@]}"} ${EXTRA_NATIVE[@]+"${EXTRA_NATIVE[@]}"} > out/k27/build-kc.log 2>&1 || { tail -5 out/k27/build-kc.log; exit 1; }
# The Bluetooth daemon requires the real consumer UC, while its hardware dependencies
# must stay inert on this board. Check the linked metadata, not just the descriptor.
if [ "$BT_STACK_CHECK" = 1 ]; then
  python3 tooling/k27/check-bluetooth-stack.py out/k27/kc-k27-native.bin >&2 || exit 1
fi
# Apple's USB host stack (PIANO_USBHOST_STACK=1) must be inert without piano-usbhost=6: gated personalities only.
if [ "${PIANO_USBHOST_STACK:-0}" = 1 ]; then
  python3 tooling/k27/check-usbhost-stack.py out/k27/kc-k27-native.bin $([ "${PIANO_USBHOST_A2:-0}" = 1 ] && echo --a2) >&2 || { rm -f out/k27/kc-k27-native.bin; exit 1; }
fi
if [ "$KC_ONLY" = 1 ]; then echo "PIANO_KC_ONLY=1: out/k27/kc-k27-native.bin ($(wc -c < out/k27/kc-k27-native.bin | tr -d ' ') bytes), no image" >&2; exit 0; fi
# PIANO_TRUST / PIANO_SEED: another trust cache and Data seed for a test (e.g. tooling/userland/stage.py's, with a staged plugin).
# The Data store (docs/data-store.md): out/ram opens it (data-persist=2) only when its seed is the installed one (PIANO_INSTALLED_SEED in
# ~/.config/piano/env), else Data is volatile; build-ram-images.py prints which on stderr. PIANO_DATA_PERSIST=0|1|2 overrides it,
# PIANO_DATA_STORE_REPLACE=1|<8 hex> and PIANO_DATA_STORE_FLATTEN=1 add data-store-replace / data-store-flatten=1.
COMMON=(--fd out/fd/piano-uefi-A-bundled.fd --fd-name A-bundled --kc out/k27/kc-k27-native.bin --trust "${PIANO_TRUST:-$BASE_TRUST}"
        --seed "${PIANO_SEED:-$BASE_SEED}" --adt "${PIANO_ADT:-$ADT_OUT}" --utc "$(date +%s)")
# An explicitly set PIANO_PROFILE passes through as --profile (build-ram-images.py also reads
# the environment itself; explicit keeps this call self-describing whichever default that side
# carries). Unset leaves the bare call exactly as it was — the image builder's own defaults
# (and its PIANO_DATA_PERSIST handling) stay authoritative.
if [ -n "${PIANO_PROFILE:-}" ]; then
  COMMON+=(--profile "$PIANO_PROFILE")
fi
# The dump image only lets our UEFI read the previous run's log; its XNU never touches the Data store (data-persist=0), so a dump
# image with another seed cannot reset the store of the installed system (docs/persistent-boot.md).
# When the primary seed is a pinned base (base.json without userland.json), use PIANO_DUMP_SEED (or staged full-parity seed) for
# out/ram-dump so boot_args.check_userland() verifies merged boot-argument readers without weakening any check.
DUMP_SEED="${PIANO_DUMP_SEED:-}"
PRIMARY_SEED="${PIANO_SEED:-$BASE_SEED}"
if [ -z "$DUMP_SEED" ] && [ ! -f "$(dirname "$PRIMARY_SEED")/userland.json" ] \
   && [ -f "out/userland/full-parity/scratch-data.img" ] \
   && [ -f "out/userland/full-parity/userland.json" ]; then
  DUMP_SEED="out/userland/full-parity/scratch-data.img"
fi
DUMP_COMMON=("${COMMON[@]}")
if [ -n "$DUMP_SEED" ]; then
  [ -f "$DUMP_SEED" ] || { echo "PIANO_DUMP_SEED missing: $DUMP_SEED" >&2; exit 1; }
  DUMP_COMMON=()
  skip_next=0
  for tok in "${COMMON[@]}"; do
    if [ "$skip_next" = 1 ]; then
      DUMP_COMMON+=("$DUMP_SEED")
      skip_next=0
    elif [ "$tok" = "--seed" ]; then
      DUMP_COMMON+=("--seed")
      skip_next=1
    else
      DUMP_COMMON+=("$tok")
    fi
  done
fi
PIANO_DATA_STORE_REPLACE= PIANO_DATA_STORE_FLATTEN= PIANO_RESET_AFTER=1 PIANO_DATA_PERSIST=0 python3 tooling/bootimg/build-ram-images.py "${DUMP_COMMON[@]}" --out out/ram-dump > out/k27/build-ram-dump.log 2>&1 &
DUMP_PID=$!
# RAM16G R1 uses an opt-in placeholder in the primary RAM payload.
if [ "${PIANO_EXTRA_RAM:-0}" = 1 ]; then COMMON+=(--extra-ram); fi
RAM_STATUS=0
python3 tooling/bootimg/build-ram-images.py "${COMMON[@]}" --out out/ram | tail -1 || RAM_STATUS=$?
wait "$DUMP_PID" || { tail -3 out/k27/build-ram-dump.log >&2; exit 1; }
exit "$RAM_STATUS"
