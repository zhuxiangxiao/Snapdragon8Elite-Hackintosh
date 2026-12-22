# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Source-level invariants for the metal-v2 120 Hz performance pass.

Pins the cross-component contracts that must not drift without a matching edit:
the UBWC 4.0 uncompressed sentinel byte parity across the Rust layout, the A740
emitter header and the A830 Gen8 layout mirror; the WindowServer texture-pool
single-surface caps and post-carveout usable-RAM tiers; the bounded status-page
spin default; the DPU UBWC scanout capability query (sysctl order + 2 s cache);
the NO_CPU_MAP capability plumbing and its Ubwc4 exclusion; the open-pass commit
guard; the three-state atomic lazy vmObjectId resolution, the direct fast-path
identity stamping and the fault-quarantine settle; and the exception-free
Objective-C++ guard in the backend unit.
"""
import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
NM = ROOT / "metal-v2" / "unixnu-nativemetal"
MM = NM / "objc" / "NativeAdrenoMetalV2" / "NativeAdrenoMetalV2.mm"
FFI_H = NM / "objc" / "NativeAdrenoMetalV2" / "NativeMetalV2FFI.h"
OBJC_TEST = NM / "objc" / "NativeAdrenoMetalV2" / "tests" / "nmv2_objc_runtime_test.mm"
LAYOUT_RS = NM / "rust" / "metal-plan" / "src" / "layout.rs"
BATCH_RS = NM / "rust" / "metal-plan" / "src" / "batch_builder.rs"
UBWC_A740_H = NM / "cpp" / "pm4-a740" / "include" / "pm4_a740" / "ubwc_a740.h"
LAYOUT_A830_H = NM / "cpp" / "pm4-a830" / "include" / "pm4_a830" / "layout_a830.h"
FFI_RS = NM / "rust" / "native-metal-v2-ffi" / "src" / "lib.rs"
BACKEND_RS = NM / "rust" / "backend-xnu-adreno" / "src" / "lib.rs"
SCHEMA_RS = NM / "schema" / "rust" / "src" / "resource.rs"


def read(path):
    return path.read_text(encoding="utf-8")


class UbwcSentinelParity(unittest.TestCase):
    """The 0x1F sentinel must move together in all three components or the
    UBWC uncompressed-byte gate mismatches between plan and emit."""

    def test_rust_layout_uses_0x1f_with_u32_mirror(self):
        t = read(LAYOUT_RS)
        self.assertIn("pub const ADRENO740_UBWC_UNCOMPRESSED_BYTE: u8 = 0x1F;", t)
        self.assertIn("pub const ADRENO740_UBWC_UNCOMPRESSED_U32: u32 = 0x1F1F_1F1F;", t)

    def test_a740_header_synced_with_u32(self):
        t = read(UBWC_A740_H)
        self.assertIn("#define NM_A740_UBWC_UNCOMPRESSED_BYTE   UINT8_C(0x1F)", t)
        self.assertIn("#define NM_A740_UBWC_UNCOMPRESSED_U32    UINT32_C(0x1F1F1F1F)", t)

    def test_a830_gen8_mirror_synced(self):
        t = read(LAYOUT_A830_H)
        self.assertIn("#define NM_A740_UBWC_UNCOMPRESSED_BYTE   UINT8_C(0x1F)", t)
        self.assertIn("#define NM_A740_UBWC_UNCOMPRESSED_U32    UINT32_C(0x1F1F1F1F)", t)

    def test_no_stale_0xff_sentinel_references(self):
        for p in (MM, FFI_H, OBJC_TEST, LAYOUT_RS, UBWC_A740_H, LAYOUT_A830_H, FFI_RS, BACKEND_RS):
            for line in read(p).splitlines():
                low = line.lower()
                if "0xff" in low and ("uncompressed" in low or "flag plane" in low):
                    self.fail(f"stale 0xFF sentinel reference in {p.name}: {line.strip()}")


class WindowServerTexturePool(unittest.TestCase):
    def test_single_surface_caps(self):
        t = read(MM)
        self.assertIn("kNMV2OwnedTexPoolMaxSingleBytes = 48ULL * 1024ULL * 1024ULL", t)
        self.assertIn("kNMV2OwnedTexPoolMaxSingleBytesWs = 64ULL * 1024ULL * 1024ULL", t)
        self.assertIn("kNMV2OwnedTexPoolLargeSingleFloorBytes = 96ULL * 1024ULL * 1024ULL", t)

    def test_uma_tiers_and_ws_floor(self):
        t = read(MM)
        self.assertIn("nm_v2_is_large_uma_macos", t)
        self.assertIn("nm_v2_is_xlarge_uma_macos", t)
        self.assertIn("12ULL * 1024ULL * 1024ULL * 1024ULL", t)
        self.assertIn("20ULL * 1024ULL * 1024ULL * 1024ULL", t)
        # WindowServer keeps the verified 8 s idle floor (expanded xlarge UMA pool tier).
        self.assertIn("if (nm_v2_is_window_server_proc()) return 8000ULL * 1000ULL * 1000ULL;", t)

    def test_gpu_private_switch_has_single_read_source(self):
        t = read(MM)
        self.assertNotIn('getenv("NM_V2_DISABLE_A830_GPU_PRIVATE")', t)
        self.assertIn("nm_v2_a830_gpu_private_probe()", t)


class StatusPageSpin(unittest.TestCase):
    def test_default_spin_is_15us(self):
        self.assertIn("const NMV2_DEFAULT_WAIT_SPIN_US: u64 = 15;", read(FFI_RS))


class DpuUbwcScanoutQuery(unittest.TestCase):
    def test_unixnu_sysctl_first_with_opd2404_fallback_and_cache(self):
        t = read(MM)
        self.assertIn("nm_v2_dpu_ubwc_scanout_mode", t)
        self.assertIn('sysctlbyname("hw.unixnu_dpu_ubwc_scanout"', t)
        self.assertIn('sysctlbyname("hw.opd2404_dpu_ubwc_scanout"', t)
        # 2 s atomic cache: the query must not re-enter the kernel per IOSurface bind.
        self.assertIn("2000ULL * 1000ULL * 1000ULL", t)


class NoCpuMapCapability(unittest.TestCase):
    def test_schema_bit_present(self):
        self.assertIn("pub const NO_CPU_MAP: u32 = 1 << 7;", read(SCHEMA_RS))

    def test_ffi_and_backend_honor_flag(self):
        self.assertIn("visibility_flags::NO_CPU_MAP", read(FFI_RS))
        self.assertIn("visibility_flags::NO_CPU_MAP", read(BACKEND_RS))

    def test_ubwc4_is_excluded_until_a_gpu_meta_clear_exists(self):
        # A (Texture2D, Ubwc4, cpu_access_mask == 0) allocation must keep the CPU mapping: the
        # backend's synchronous 0x1F flag-plane init and UBWC_APPROVED_BY_BACKEND both need the
        # CPU view, and mark_cpu_written on an unmapped BO breaks reset_ubwc_flag_plane.
        ffi = read(FFI_RS)
        self.assertIn("""            capability_flags: if req_cpu_access == 0
                && kind == ResourceKind::Texture2D as u16
                && layout != ImageLayout::Ubwc4 as u16
            {""", ffi)
        backend = read(BACKEND_RS)
        self.assertIn("""                let use_a830_gpu_private = self.a830_gpu_private_supported()
                    && ubwc_layout.is_none()
                    && (req.visibility.cpu_access_mask == 0 || no_cpu_map);""", backend)


class OpenPassCommitGuard(unittest.TestCase):
    def test_plan_accessor_and_commit_guard(self):
        self.assertIn("pub fn active_pass_id(&self) -> u32", read(BATCH_RS))
        self.assertIn("if p.active_pass_id() != 0 {", read(FFI_RS))


class LazyVmObjectResolution(unittest.TestCase):
    def test_phys_range_defers_and_caches(self):
        t = read(MM)
        self.assertIn("vmObjQueried", t)
        self.assertIn("queryVmObj", t)

    def test_three_state_atomic_protocol(self):
        # 0=unqueried, 1=resolving, 2=ready, touched only through the Clang __atomic_* builtins:
        # values are stored before the RELEASE store of READY and readers ACQUIRE-load, so an
        # ARM64 racer can never observe state 2 with half-written values.
        t = read(MM)
        self.assertIn("0=unqueried, 1=resolving, 2=ready", t)
        self.assertIn("NMV2_VM_OBJ_UNQUERIED = 0u", t)
        self.assertIn("NMV2_VM_OBJ_RESOLVING = 1u", t)
        self.assertIn("NMV2_VM_OBJ_READY", t)
        self.assertIn("__atomic_load_n(&r.vmObjQueried, __ATOMIC_ACQUIRE)", t)
        self.assertIn("__atomic_store_n(&r.vmObjQueried, NMV2_VM_OBJ_READY, __ATOMIC_RELEASE)", t)
        self.assertIn("__atomic_compare_exchange_n(&r.vmObjQueried, &expected, NMV2_VM_OBJ_RESOLVING", t)
        # The lazy overlap path settles through the helper instead of plain field writes.
        self.assertIn("nm_v2_phys_range_settle(a);", t)
        self.assertIn("nm_v2_phys_range_settle(b);", t)
        self.assertNotIn("a.vmObjQueried = 1u", t)
        self.assertNotIn("b.vmObjQueried = 1u", t)

    def test_direct_fast_path_stamps_root_identity(self):
        # The direct IOSurface fast paths stamp the root's once-cached identity (plane offset
        # added to the root's page-base offset) instead of leaving the ranges lazy.
        t = read(MM)
        self.assertIn("nm_v2_vm_obj_stamp(p0PhysRange, root->_vmObjectId,", t)
        self.assertIn("root->_vmObjectOffset + planeOffsetFromPage", t)
        self.assertIn("nm_v2_vm_obj_stamp(p1PhysRange, root->_vmObjectId,", t)
        self.assertIn("root->_vmObjectOffset + p1OffPage", t)
        self.assertIn("nm_v2_vm_obj_stamp(slicePhysRange, root->_vmObjectId,", t)
        self.assertIn("root->_vmObjectOffset + sliceOffsetFromPage", t)

    def test_fault_quarantine_settles_before_push(self):
        # Ranges pushed into _faultedDirectRanges are settled while the lease still pins the
        # IOSurface: a vmObjQueried != 2 copy would outlive the mapping and let a recycled user
        # VA answer identity queries later.
        t = read(MM)
        self.assertIn("""                    for (const NMV2PhysRange &wr : _inFlightDirectLeases[i].writeRanges) {
                        NMV2PhysRange settled = wr;
                        nm_v2_phys_range_settle(settled);
                        _faultedDirectRanges.push_back(settled);
                    }""", t)
        self.assertIn("""                    for (const NMV2PhysRange &rr : _inFlightDirectLeases[i].readRanges) {
                        NMV2PhysRange settled = rr;
                        nm_v2_phys_range_settle(settled);
                        _faultedDirectRanges.push_back(settled);
                    }""", t)


class ExceptionFreeBackendUnit(unittest.TestCase):
    def test_no_objc_exception_constructs_in_backend_mm(self):
        t = read(MM)
        self.assertNotIn("@try", t)
        self.assertNotIn("@finally", t)


if __name__ == "__main__":
    unittest.main()
