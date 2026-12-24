# Runbook: Memory diagnostics

On-device memory profiling for the 24 GB Xiaomi Pad 8 Pro (`piano`,
macOS 27.3 `26C5035r`) over the COM5 serial console (`uid=0`). Zero CLT,
zero source changes: every command below runs from the shipping kernel
with `sysctl`/`vm_stat`/`top`/`footprint`/`ioreg` only.

Hard rules for this runbook:

- The k27 kernel uses **4 KiB pages**: every page count converts with
  4096 B, never 16 KiB (a 4× misread otherwise).
- COM5 writes go through `tools/windows/com5_run.ps1` — 32-byte chunks
  with 10 ms pacing, one line at a time.
- Every blocking command is wrapped in `perl -e 'alarm …; exec @ARGV'`
  so a wedged tool can never hang the console.
- Every `sysctl` uses `-i` so an unknown OID is skipped, not fatal.
- `sysctl -i hw.memsize hw.pagesize` etc. are tolerant by design; the
  `awk` filter below derives MiB from the page size `vm_stat` itself
  reports.
- GPU residency / VA-size traces are captured on **COM4** in parallel
  (separate console), not on COM5.

## 1. Command set (COM5, uid=0, 32 B / 10 ms per line)

```bash
sysctl -i hw.memsize hw.pagesize vm.pages vm.pagesize vm.page_free_count vm.page_wire_count vm.page_purgeable_count vm.page_pageable_internal_count
sysctl -i vm.compressor_mode vm.compressor_is_active vm.compressor_available_space vm.compressor_pool_size vm.compressor_bytes_used vm.compressor_input_bytes vm.compressor_compressed_bytes vm.swapusage
sysctl -i kern.memorystatus_level kern.memorystatus_vm_pressure_level kern.maxvnodes vm.outside_memory
vm_stat | awk 'NR==1{match($0,/[0-9]+/);ps=substr($0,RSTART,RLENGTH)+0;printf("page_size=%d B\n",ps);next} /:/{gsub(/\./,"",$NF);printf("%-34s %10s pages (%8.2f MiB)\n",$1" "$2,$NF,($NF*ps)/1048576)}'
perl -e 'alarm 12; exec @ARGV' memory_pressure -Q
perl -e 'alarm 12; exec @ARGV' zprint 2>/dev/null | head -n 40
perl -e 'alarm 15; exec @ARGV' top -l 1 -o mem -n 20 -stats pid,command,mem,purg,cmprs,rprvt,kprvt
WS_PID=$(pgrep -nx WindowServer); if [ -n "$WS_PID" ]; then perl -e 'alarm 15; exec @ARGV' footprint -p "$WS_PID" 2>/dev/null | grep -E "Footprint|Dirty|AUTH|shared|IOSurface|MALLOC|Summary|total" | head -n 40; fi
sysctl -i machdep.piano_gpu_paged machdep.piano_gpu_pt machdep.piano_gpu_tier machdep.piano_gpu_refusals machdep.piano_gpu_pool_bypass machdep.piano_gpu_wire_workers
sysctl -i machdep.piano_data_io machdep.piano_data_concurrent machdep.piano_extra_ram_video
ioreg -rc PianoCamera -r -d 1 | grep -iE "piano-camera|level|survey" | head -n 20
ioreg -l -p IODeviceTree -n chosen -d 1 | grep -iE "boot-args|piano-extra-ram|darwinboot-memory" | head -n 20
```

### Why each line is shaped this way (audit notes)

- `vm.compressor_pool_size` is **not** a native upstream XNU OID on the
  current kernel line — it reports `unknown oid` and a non-zero status
  until the compressor pool sizing lands. That is why every `sysctl`
  line carries `-i`, and why the native OIDs (`vm.compressor_available_space`,
  `vm.page_wire_count`, `vm.page_purgeable_count`,
  `kern.memorystatus_vm_pressure_level`, `vm.outside_memory`) are in the
  first three lines.
- Bare `vm_stat` page counts are trivially misread as 16 KiB (4×); the
  `awk` filter prints the page size from the header and converts every
  row to MiB with it.
- `zprint` and `top` can stall under heavy pressure — the `alarm`
  wrappers bound them (12 s / 15 s), and `top` carries `kprvt` besides
  `rprvt`/`cmprs` so kernel-resident pages are visible.
- The `footprint` line pins a single PID (`pgrep -nx WindowServer`),
  greps for the summary fields (`Footprint|Dirty|AUTH|shared|IOSurface|
  MALLOC|Summary|total`) instead of a blind `head -n 30` that used to
  cut the tail summary, and is `alarm`-bounded.
- The last two `ioreg` lines cover the two surfaces that have **no
  sysctl**: PianoCamera properties and the `/chosen` memory-handoff
  boot-args snapshot.

## 2. Naming traps — sysctls that do NOT exist

| Trap | Reality |
|---|---|
| `machdep.piano_extra_ram_gpu` | **Does not exist.** GPU slab/wired state: `machdep.piano_gpu_tier` (plus `piano_gpu_paged` / `piano_gpu_pt` / `piano_gpu_refusals` above). |
| `machdep.piano_extra_ram_camera` | **Does not exist.** Camera has no sysctl at all: `ioreg -rc PianoCamera -r -d 1`. |
| `machdep.piano_extra_ram_dsp` | **Does not exist.** No DSP sysctl on this line. |
| `machdep.piano_extra_ram_video` | **Exists** (the one real `piano_extra_ram_*` knob) — keep it in the set; idle reads `"not started"`. |

## 3. Pressure ladder and baseline recording

Run the command set (section 1) at each level; record the table below.
COM4 runs concurrently for GPU `residency` / `va/sizes` traces at L2+.

| Level | Load scenario | Key readings | Purpose |
|---|---|---|---|
| **L0 idle** | Desktop idle 5 min | `hw.memsize` (confirm ~21 GiB usable of 24), `vm_stat` wired/free, `machdep.piano_data_io` (confirm `direct=1`), `piano_gpu_paged` zero rows, `piano_gpu_pt` table pages, `piano_extra_ram_video` (`"not started"`) | Establish the true idle floor (kext wired ~100–180 MiB expected; check `dyld_shared_cache` AUTH multi-process inflation) |
| **L1 light** | WindowServer + everyday apps (Safari/Finder/terminal) | `vm.compressor_bytes_used`, `top` `rprvt`/`cmprs`, `piano_gpu_pt` mapped vs cap | Per-process private pages and GPU mapping watermark on a normal desktop |
| **L2 medium** | Browser 20+ tabs (video/WebGL) + an Electron app (QQ etc.) | COM4 `residency` / `va/sizes` rows, IOSurface `imports` counts, per-process cap refusals | Whether cross-process IOSurface double-accounting approaches the 5632/7168 MiB red lines |
| **L3 heavy** | Large-memory/AI/game stress until `memory_pressure` hits WARN/CRITICAL | `vm.compressor_bytes_used` vs the 6 GiB ceiling, `kern.memorystatus_level`, memorystatus/jetsam kills, and L3→L0 recovery (wired and GPU `owned-*` falling back) | Validates the 4 KiB free-page reserve, the 6 GiB compressor ceiling, background-kill thresholds, and complete UMD pressure reclaim (no leaks) |

### Baseline record

| Date | Level | Key readings | Notes |
|---|---|---|---|
| | L0 | | |
| | L1 | | |
| | L2 | | |
| | L3 | | |

After an L3→L0 recovery, re-run the L0 readings: wired memory and GPU
`owned-*` counters must fall back toward the idle floor; anything stuck
high is a reclaim leak worth filing.