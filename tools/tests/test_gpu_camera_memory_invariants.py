# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Source-level invariants for the GPU/SMMU memory hardening pass.

Pins the cross-component contracts that must not drift without a matching edit: the kept-empty
L3 -> L2 2 MiB block promotion in the on-demand page-table kit (ARMv8 Break-Before-Make step
order, and the underflow-free table count that no longer subtracts counters), the huge2m
fragmentation backoff (2 ms stall threshold, 2 s inert window, host-test determinism preserved),
the pt5 telemetry row exposing the unique mapped bytes, the non-render wired bytes and the L2
promotions through the whole chain (stats struct, VM, line formatter, sysctl row count), the
host regression asserting the promotion reclaims the emptied L3 page, and the camera's lazy raw
capture buffer (allocated outside the lock on first request, published under the lock, dropped
on sleep with the release after the unlock).
"""
import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
PAGED_H = ROOT / "drivers" / "PianoA830" / "kits" / "ArmSmmu4K" / "ArmSmmu4KPaged.h"
PAGED_C = ROOT / "drivers" / "PianoA830" / "kits" / "ArmSmmu4K" / "ArmSmmu4KPaged.c"
MEM_CPP = ROOT / "drivers" / "PianoA830" / "adreno830" / "NativeAdrenoMemory.cpp"
VM_H = ROOT / "drivers" / "PianoA830" / "adreno830" / "NativeAdrenoVm.h"
VM_CPP = ROOT / "drivers" / "PianoA830" / "adreno830" / "NativeAdrenoVm.cpp"
LINE_H = ROOT / "drivers" / "PianoA830" / "adreno830" / "NativeAdrenoPagedLine.h"
BOARD_CPP = ROOT / "drivers" / "PianoA830" / "board" / "PianoA830.cpp"
VM_TEST = ROOT / "drivers" / "PianoA830" / "adreno830" / "tests" / "test_vm_paged2m.cpp"
CAMERA_CPP = ROOT / "drivers" / "PianoCamera" / "PianoCamera.cpp"


def read(path):
    return path.read_text(encoding="utf-8")


def between(text, start, end):
    i = text.index(start)
    j = text.index(end, i + len(start))
    return text[i:j]


def ordered(segment, markers):
    """Every marker must occur, strictly after the previous one."""
    pos = -1
    for marker in markers:
        found = segment.index(marker)
        assert found > pos, f"out of order or missing: {marker}"
        pos = found


class BbmPromotionInvariants(unittest.TestCase):
    def test_counter_and_commit_fields(self):
        header = read(PAGED_H)
        self.assertIn("l2_promotions", header)
        source = read(PAGED_C)
        self.assertIn("size_t tables_new;", source)
        self.assertIn("uint64_t l2_promotions;", source)
        # The promotion check needs table_empty before commit_walk: a forward declaration must
        # precede the walk, and the definition must still exist exactly once more.
        decl = "static int table_empty(Space *s,const volatile uint64_t *table);"
        self.assertIn(decl, source)
        self.assertLess(source.index(decl), source.index("static ArmSmmu4KStatus commit_walk("))

    def test_bbm_step_order_in_commit_walk(self):
        source = read(PAGED_C)
        walk = between(source, "static ArmSmmu4KStatus commit_walk(", "\n/* A rolled-back map:")
        self.assertIn("table_empty(s,child)", walk)
        promo = between(walk, "const uint64_t old_l3_pa=entry&PA_MASK;", "|x->block_bits;")
        ordered(promo, [
            "table[index]=0;",            # break: clear the table descriptor
            "publish(s,table)",           # publish the break
            "s->bbm_sync(",               # sync the walk caches
            "count_drop(s,3);",           # account the emptied L3 page
            "s->pages.release(",          # hand it back
            "BLOCK_PA_MASK",              # make the L2 block
        ])

    def test_map_uses_tables_new_not_unsigned_subtraction(self):
        source = read(PAGED_C)
        self.assertIn("plan->tables_new=x.tables_new;", source)
        self.assertNotIn("table_pages-tables_before", source)
        self.assertGreaterEqual(source.count("++x->tables_new;"), 2)   # both link sites
        self.assertIn("c->l2_promotions+=x.l2_promotions;", source)


class Huge2mBackoffInvariants(unittest.TestCase):
    def test_backoff_state_constants_and_entry_check(self):
        source = read(MEM_CPP)
        self.assertIn("static uint64_t huge2mBackoffUntilUs=0;", source)
        self.assertIn("NativeAdrenoHuge2mStallThresholdUs=2000", source)
        self.assertIn("NativeAdrenoHuge2mBackoffUs=2000000", source)
        fn = source[source.index("IOReturn NativeAdrenoMemory::allocateHuge2m("):]
        entry = between(fn, "{\n", "const size_t fullChunks")
        self.assertIn("huge2mBackoffUntilUs", entry)
        self.assertIn("kIOReturnNoResources", entry)

    def test_post_loop_stall_and_refusal_trigger_backoff(self):
        source = read(MEM_CPP)
        fn = source[source.index("IOReturn NativeAdrenoMemory::allocateHuge2m("):]
        tail = between(fn, 'failure_={"huge2m-layout",kIOReturnUnsupported};', "if(status!=kIOReturnSuccess) {")
        self.assertIn("huge2mBackoffUntilUs", tail)
        self.assertIn("NativeAdrenoHuge2mStallThresholdUs", tail)
        self.assertIn("kIOReturnNoMemory", tail)


class TelemetryInvariants(unittest.TestCase):
    def test_stats_fields_and_vm_assignments(self):
        self.assertIn("uint64_t unique_mapped=0,non_render_wired=0,l2_promotions=0;", read(VM_H))
        source = read(VM_CPP)
        self.assertIn("out->unique_mapped=__atomic_load_n(&unique_bytes_,__ATOMIC_RELAXED);", source)
        self.assertIn("out->non_render_wired=__atomic_load_n(&native_adreno_gpu_non_render_wired_bytes,__ATOMIC_RELAXED);", source)
        self.assertIn("out->l2_promotions=pg_->space.counters.l2_promotions;", source)

    def test_pt5_row_and_sysctl_row_count(self):
        line = read(LINE_H)
        self.assertIn("case 5:", line)
        self.assertIn('"pt5: uniq %lluM wired %lluM l2_prom %llu"', line)
        board = read(BOARD_CPP)
        self.assertIn("row=0;row<6", board)
        self.assertIn("rows 1-5", board)


class HostRegressionInvariants(unittest.TestCase):
    def test_paged2m_kept_empty_promotion_case(self):
        test = read(VM_TEST)
        self.assertIn("tables_with_empty_l3", test)
        self.assertIn("st.l2_promotions==1", test)
        self.assertIn("st.table_pages==tables_with_empty_l3-1", test)
        self.assertIn("auditTables(&audit)==kIOReturnSuccess", test)


class CameraLazyRawBufferInvariants(unittest.TestCase):
    def test_serve_has_no_eager_alloc_and_uses_the_lazy_helper(self):
        source = read(CAMERA_CPP)
        serve = between(source, "void PianoCamera::serve()", "\n// ---")
        self.assertNotIn("inTaskWithOptions", serve)
        self.assertIn("ensureRawBuffer()", serve)
        request = between(serve, "const PianoCameraCaptureArgs q = gRequest;", 'note("level 5: capture')
        self.assertIn("ensureRawBuffer()", request)
        self.assertIn("gRequestResult = kIOReturnNoMemory", request)
        self.assertIn("continue;", request)

    def test_helper_allocates_outside_then_publishes_under_the_lock(self):
        source = read(CAMERA_CPP)
        helper = between(source, "static IOReturn ensureRawBuffer()", "// Level 5:")
        self.assertIn("inTaskWithOptions", helper)
        self.assertIn("getBytesNoCopy", helper)
        self.assertLess(helper.index("inTaskWithOptions"), helper.index("IOLockLock(gServeLock)"))
        self.assertIn("gRawMem = mem;", helper)

    def test_sleep_drops_the_buffer_releasing_after_the_unlock(self):
        source = read(CAMERA_CPP)
        power = source[source.index("IOReturn PianoCamera::setPowerState("):]
        self.assertIn("gRawMem = nullptr;", power)
        self.assertLess(power.index("IOLockUnlock(gServeLock)"), power.index("drop->release()"))

    def test_client_memory_stays_lock_protected(self):
        source = read(CAMERA_CPP)
        client = between(source, "IOReturn PianoCameraUserClient::clientMemoryForType(", "// Block new capture")
        self.assertIn("IOLockLock(gServeLock)", client)
        self.assertIn("kIOReturnBadArgument", client)


if __name__ == "__main__":
    unittest.main()
