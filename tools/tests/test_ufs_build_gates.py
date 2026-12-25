#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source-level guards for the native UFS kext build and its GIC SPI completion path.

Pins the contracts that must not drift without a matching edit: the build script drops
the poll-only define, carries the drivers include, and probes the kernel's exports for
the CPU QoS symbol; the driver declares the armcpu_spi entry points as strong
imports and publishes IRQ mode before unmasking the host controller's interrupt enable;
the stage-1 coherent SMMU stream keeps its table-before-lock ordering and the
last-match boot-arg fallback parser; the
boot-args tool replaces an overridden token in place; and the Data engine's drain
barrier, deferred write-back durability, zero-copy batch bridge, the sync path's
drain-then-flush ordering and the callback publication order keep their pinned
contracts.

Run: python3 -m unittest discover -s tools/tests -v
"""

import importlib.util
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BUILD_SCRIPT = REPO / "tooling" / "k27" / "build-native-ufs.sh"
DRIVER_SOURCE = REPO / "drivers" / "NativeUfs" / "NativeUfs.cpp"
SMMU_HEADER = REPO / "drivers" / "NativeUfs" / "SmmuTakeover.h"
LAYOUT_HEADER = REPO / "drivers" / "NativeUfs" / "RootTransportLayout.h"
COMMANDS_HEADER = REPO / "drivers" / "NativeUfs" / "RootCommands.h"
BOOT_ARGS_TOOL = REPO / "tooling" / "adt" / "boot_args.py"
ASYNC_QUEUE_HEADER = REPO / "drivers" / "NativeUfs" / "UfsAsyncQueue.h"
CPU_QOS_HEADER = REPO / "drivers" / "NativeUfs" / "UfsCpuQos.h"
RESET_HEADER = REPO / "drivers" / "NativeUfs" / "UfsReset.h"
RAMBLOCK_SOURCE = REPO / "drivers" / "NativeRamBlock" / "NativeRamBlock.cpp"
BARRIER_HEADER = REPO / "drivers" / "NativeRamBlock" / "BlockBarrier.h"
OVERLAY_HEADER = REPO / "drivers" / "NativeRamBlock" / "PersistOverlay.h"
CONCURRENT_HEADER = REPO / "drivers" / "NativeRamBlock" / "ConcurrentDirect.h"
RAMBLOCK_TEST_RUNNER = REPO / "drivers" / "NativeRamBlock" / "Test" / "run-tests.sh"
BARRIER_TEST = REPO / "drivers" / "NativeRamBlock" / "Test" / "block_barrier.cpp"
WRITEBACK_TEST = REPO / "drivers" / "NativeRamBlock" / "Test" / "persist_writeback.cpp"
KEXT_JSON = REPO / "tooling" / "k27" / "kext" / "NativeUfs.json"


class UfsBuildGateTest(unittest.TestCase):
    def test_build_native_ufs_drops_poll_only_and_adds_drivers_include(self):
        script = BUILD_SCRIPT.read_text()
        self.assertNotIn("NATIVE_UFS_POLL_ONLY", script)
        self.assertIn('-I "$D/drivers/include"', script)
        self.assertIn("NATIVE_UFS_CPU_QOS=1", script)
        self.assertIn("piano_find_llvm_nm", script)
        self.assertIn("piano_cpuidle_latency_hold", script)
        self.assertIn("${K27_KERNEL:-$K/out/k27/kernel-k27-0059-native.macho}", script)

    def test_native_ufs_spi_exports_and_enable_sequence(self):
        source = DRIVER_SOURCE.read_text()
        self.assertNotIn("NATIVE_UFS_POLL_ONLY", source)
        self.assertIn("armcpu_spi_mask", source)
        for line in source.splitlines():
            if "armcpu_spi_" in line:
                self.assertNotIn("weak_import", line)
        self.assertIn("armcpu_spi_attach", source)
        self.assertNotIn("armcpu_spi_enable", source)
        self.assertNotIn("armcpu_spi_disable", source)
        self.assertIn("kUfsIrqReadbackLevel = 0xA003u", source)
        # The kext descriptor declares the stand-in library providing the apps-SMMU owner lock.
        descriptor = KEXT_JSON.read_text()
        self.assertIn('"com.unixnu.driver.ARMPlatformStandIn": "1.0.0"', descriptor)

        start = source.index("static void hostEnableInterrupt (void)")
        end = source.index("\n}\n", start)
        body = source[start:end]
        markers = [
            "hostWrite (0x24, 0)",
            "hostWrite (0x20, ~0U)",
            "armcpu_spi_attach",
            "armcpu_spi_mask (kUfsIrq, false)",
            "__atomic_store_n (&gIrqMode, true, __ATOMIC_RELEASE)",
            "hostWrite (0x24, kUfsIrqEnableMask)",
        ]
        positions = []
        for marker in markers:
            self.assertIn(marker, body)
            positions.append(body.index(marker))
        self.assertEqual(positions, sorted(positions))

    def test_boot_args_override_tokens_replaces_in_place(self):
        spec = importlib.util.spec_from_file_location("piano_boot_args_tool", BOOT_ARGS_TOOL)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        base = ["native-ufs-dma-coherent=2", "data-persist=2"]
        self.assertEqual(module.override_tokens(base, ["native-ufs-dma-coherent=0"]),
                         ["native-ufs-dma-coherent=0", "data-persist=2"])
        self.assertEqual(base, ["native-ufs-dma-coherent=2", "data-persist=2"])

    def test_native_ufs_stage1_coherent_contracts(self):
        header = SMMU_HEADER.read_text()
        commands = COMMANDS_HEADER.read_text()
        source = DRIVER_SOURCE.read_text()
        # The identity block descriptor and the S2CR fault cut-off the planner and the driver share.
        self.assertIn("kSmmuStage1Block = 0x741ULL", header)
        self.assertNotIn("kSmmuCbarS1Coherent", header)
        self.assertNotIn("prepareUfsCoherentCbar", header)
        self.assertNotIn("cleanupOrphanSmmuBank", header)
        self.assertIn("kSmmuS2crFault", header)
        # The shared command path: the coherent flag, the two barriers and the last-match parser.
        self.assertIn("static bool gUfsCoherent = false;", commands)
        self.assertIn("ufsDmaWmb", commands)
        self.assertIn("ufsDmaRmb", commands)
        self.assertIn("ufsParseLastBootArgU32", commands)
        # The driver: the owner lock, the stage-1 setup in order, and the WB-cached request list.
        self.assertIn("#include <Sm8750SmmuLock.h>", source)
        self.assertIn("Sm8750AppsSmmuGuard", source)
        self.assertIn("gUfsCoherent ? 0 : kIOMapWriteCombineCache", source)
        start = source.index("static void configureStorageStream")
        end = source.index("\n}\n", start)
        body = source[start:end]
        markers = [
            "buildUfsStage1IdentityTable",
            "Sm8750AppsSmmuGuard",
            "planUfsSmmu",
            "prepareUfsContext",
            "attachUfsStream",
            "syncUfsSmmu",
        ]
        positions = []
        for marker in markers:
            self.assertIn(marker, body)
            positions.append(body.index(marker))
        self.assertEqual(positions, sorted(positions))
        self.assertNotIn("write32 (cb, 0x800", body)
        self.assertNotIn("cleanupOrphanSmmuBank", source)

    def test_native_ufs_async_engine_contracts(self):
        # The three new headers exist and carry the engine's pinned contracts.
        self.assertTrue(ASYNC_QUEUE_HEADER.exists())
        self.assertTrue(CPU_QOS_HEADER.exists())
        self.assertTrue(RESET_HEADER.exists())
        queue = ASYNC_QUEUE_HEADER.read_text()
        qos = CPU_QOS_HEADER.read_text()
        reset = RESET_HEADER.read_text()
        self.assertIn("kUfsIrqEnableMask = kUfsIrqUtrcs | kUfsIrqFatal", queue)
        self.assertIn("kUfsRequeueMax = 5", queue)
        self.assertIn("kUfsCpuQosLimitUs = 44U", qos)
        self.assertIn("kUfsCpuQosLingerUs = 10000U", qos)
        self.assertIn("namespace ufs_reset", reset)
        self.assertIn("kHostResets = 5", reset)
        # The driver: the SMMU fault circuit breaker, the cancel-wait teardown, the five async store exports and
        # the boot-arg-gated reset snapshot and auto-hibernate.
        source = DRIVER_SOURCE.read_text()
        self.assertIn("kSmmuS2crFault", source)
        self.assertIn("thread_call_cancel_wait", source)
        for export in ("native_ufs_store_read_async", "native_ufs_store_write_async",
                       "native_ufs_store_sync_async", "native_ufs_store_register_ready_cb",
                       "native_ufs_store_register_power_cb"):
            self.assertIn(export, source)
        self.assertIn("uint32_t ahitMs = 0;", source)
        self.assertIn("gUfsSdbQueue.bind (&gUfsMmio)", source)
        self.assertIn("gAsyncEngine.bind (&gUfsSdbQueue, &gAsyncPort)", source)
        self.assertIn("native-ufs-reset-snap", source)
        self.assertNotIn("gUfsSdbQueue (gUfsMmio)", source)
        self.assertNotIn("gAsyncEngine (gUfsSdbQueue", source)

    def test_native_ram_block_concurrent_barrier_and_durability_contracts(self):
        # The drain barrier header and its two host tests exist.
        self.assertTrue(BARRIER_HEADER.exists())
        self.assertTrue(BARRIER_TEST.exists())
        self.assertTrue(WRITEBACK_TEST.exists())
        # The host runner wires both in and keeps the serial-parity digest untouched.
        runner = RAMBLOCK_TEST_RUNNER.read_text()
        self.assertIn("block_barrier", runner)
        self.assertIn("persist_writeback", runner)
        self.assertIn("serial_hash=3ef1a172ffcdd70afaa4999ebf9b4bdedd5492505dff900f08169be9707c88b1", runner)
        # The zero-copy batch bridge: the C export in the driver, the PRDT-table machinery in the shared
        # header, the corrected slot indexing on both sides, and neither file carrying the (*gSlotPrds)[slot
        # mis-dereference (the declaration's (*gSlotPrds)[kMaxPrds] is a valid array declarator, not the bug).
        source = DRIVER_SOURCE.read_text()
        commands = COMMANDS_HEADER.read_text()
        self.assertIn("native_ufs_store_submit_pages_batch_async", source)
        self.assertIn("hostStoreSubmitPagesBatchAsync", commands)
        self.assertIn("gSlotPrds[slot]", source)
        self.assertIn("gSlotPrds[slotIdx[c]]", commands)
        self.assertNotIn("(*gSlotPrds)[slot", source)
        self.assertNotIn("(*gSlotPrds)[slot", commands)
        # The concurrent engine: the 8 MiB Max-IO bound, the batch/ready/power contracts, the async slot
        # count, and the barrier's paired leave() that the suspend flush-failure rollback rides.
        engine = RAMBLOCK_SOURCE.read_text()
        self.assertIn("8ULL << 20", engine)
        for contract in ("native_ufs_store_submit_pages_batch_async", "native_ufs_store_register_ready_cb",
                         "native_ufs_store_register_power_cb", "kDirectAsyncReqs", "directBarrier.leave()"):
            self.assertIn(contract, engine)
        # The deferred write-back overlay: the range/dirty/sync contracts plus the binding and flatten it keeps.
        overlay = OVERLAY_HEADER.read_text()
        for contract in ("hasRange", "markRangeDirty", "syncDeferred", "kBound", "flatten"):
            self.assertIn(contract, overlay)

    def test_native_ram_block_drain_ordering_and_callback_publication_contracts(self):
        # The sync path's engine drain: synchronizeDirect's concurrent branch drains the barrier, flushes the
        # store outside the gate, and releases the barrier either way (a failed flush must not strand waiters).
        engine = RAMBLOCK_SOURCE.read_text()
        start = engine.index("IOReturn NativeRamBlock::synchronizeDirect(IOOptionBits options)")
        end = engine.index("\n}\n", start)
        body = engine[start:end]
        for contract in ("drainEngineBarrier", "flushDirectStore(/*forceSync=*/true)", "directBarrier.leave()"):
            self.assertIn(contract, body)
        # The callback publication: the context is published before the callback (a reader that sees the
        # callback must see its context), and the fire site consumes with seq_cst + an acquire context load.
        source = DRIVER_SOURCE.read_text()
        start = source.index('extern "C" int native_ufs_store_register_ready_cb (void (*cb) (void *ctx), void *ctx)')
        end = source.index("\n}\n", start)
        body = source[start:end]
        ctxPos = body.index("__atomic_store_n (&gStoreReadyCtx, ctx, __ATOMIC_RELEASE)")
        cbPos = body.index("__atomic_store_n (&gStoreReadyCb, cb, __ATOMIC_SEQ_CST)")
        self.assertLess(ctxPos, cbPos)
        self.assertIn("__atomic_exchange_n (&gStoreReadyCb, nullptr, __ATOMIC_SEQ_CST)", body)
        self.assertIn("__atomic_load_n (&gStoreReadyCtx, __ATOMIC_ACQUIRE)", body)
        # The batch take's popcount comparison: the signed __builtin_popcount result is cast before comparing.
        commands = COMMANDS_HEADER.read_text()
        self.assertIn("static_cast<unsigned> (__builtin_popcount (available)) < wanted", commands)
        self.assertNotIn("if (__builtin_popcount (available) < wanted)", commands)

    def test_ufs_layout_prdt_and_write_policy_contracts(self):
        # The DMA layout: the 8 KiB UCD stride and the 12 KiB data offset keep every slot's descriptor and
        # PRDT table clear of the data, and the stride holds at least 256 PRDT entries.
        layout = LAYOUT_HEADER.read_text()
        self.assertIn("kUcdStride = 8192", layout)
        self.assertIn("kDataOffset = 12288", layout)
        self.assertIn("kUcdOffset + kUcdStride <= kDataOffset", layout)
        # The shared command header: the PRDT table is pinned at 256 entries and the batch submit slices
        # transfers through the adaptive chunk helper.
        commands = COMMANDS_HEADER.read_text()
        self.assertIn("kMaxPrds = 256", commands)
        self.assertIn("ufsBatchChunkBlocks", commands)
        # The driver: eight delivery threads match the 8-core reap, and readDirect's PRDT table is heap-
        # allocated (the stack array would overflow at 256 entries).
        source = DRIVER_SOURCE.read_text()
        self.assertIn("kDeliveryWorkers = 8", source)
        self.assertNotIn("UfsPrd prd[kMaxPrds]", source)
        # The concurrent engine: the adaptive batch command count, the finish snapshot's buffer/completion
        # locals, and the write path that never forces FUA on pages that are merely not yet present.
        engine = RAMBLOCK_SOURCE.read_text()
        self.assertIn("directBatchCmdCount", engine)
        self.assertIn("IOMemoryDescriptor *const buf = req->buffer;", engine)
        self.assertIn("const IOStorageCompletion comp = req->completion;", engine)
        self.assertIn("write && (force || !writeBack)", engine)
        start = engine.index("int NativeRamBlock::tryDirectAsync")
        end = engine.index("\n}\n", start)
        body = engine[start:end]
        self.assertNotIn("!allPresent", body)
        self.assertIn("const IODirection dir = write ? kIODirectionOut : kIODirectionIn;", body)
        start = engine.index("void NativeRamBlock::finishDirectAsync")
        end = engine.index("\n}\n", start)
        body = engine[start:end]
        free = body.index("directAsyncFree |= 1U << reqIdx;")
        self.assertNotIn("req->", body[free:])
        # The concurrent header: no chunk forces FUA on pages that are merely not yet present.
        concurrent = CONCURRENT_HEADER.read_text()
        self.assertNotIn("!ov.hasRange(", concurrent)

    def test_native_ufs_store_async_snapshot_before_slot_give(self):
        # Mirror finishDirectAsync's free-before-deref guard on NativeUfs: both hostStoreAsyncDone
        # and hostStoreRequeueRun must snapshot done/ctx before calling hostSlotGive, so concurrent
        # slot reuse cannot overwrite gStoreAsync[slot] and orphan the original request.
        source = DRIVER_SOURCE.read_text()

        start = source.index("static void hostStoreAsyncDone")
        end = source.index("\n}\n", start)
        done_body = source[start:end]
        give = done_body.index("hostSlotGive (slot, true);")
        self.assertLess(done_body.index("const auto done = sa->done;"), give)
        self.assertLess(done_body.index("void *const ctx = sa->ctx;"), give)
        self.assertNotIn("sa->", done_body[give:])

        start = source.index("static void hostStoreRequeueRun")
        end = source.index("\n}\n", start)
        requeue_body = source[start:end]
        first_give = requeue_body.index("hostSlotGive (s, true);")
        self.assertLess(requeue_body.index("const auto done = sa.done;"), first_give)
        self.assertLess(requeue_body.index("void *const ctx = sa.ctx;"), first_give)
        self.assertEqual(requeue_body.count("hostSlotGive (s, true);"), 3)
        self.assertNotIn("sa.done", requeue_body[first_give:])
        self.assertNotIn("sa.ctx", requeue_body[first_give:])


if __name__ == "__main__":
    unittest.main()
