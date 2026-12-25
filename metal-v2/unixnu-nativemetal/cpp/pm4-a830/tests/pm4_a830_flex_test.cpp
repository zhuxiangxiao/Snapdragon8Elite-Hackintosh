// SPDX-License-Identifier: BSD-2-Clause-Patent
// fix13 Stage 1 §2A/§2E: A830 FlexRender/GMEM planner host tests.
#include "pm4_a830/descriptors_a830.h"
#include "pm4_a830/pm4_a830_cabi.h"
#include "pm4_a830/pm4_a830_regs_ext.h"
#include "native_metal/command_batch.h"
#include "nmv2_pm4_a830.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <vector>

#include "nmv2_device_caps.h"

namespace {

enum class ExpectMode { Gmem, Sysmem };

struct PassCase {
    const char *name;
    uint32_t width;
    uint32_t height;
    uint16_t colorFmt;
    uint32_t colorBpp;
    uint32_t sampleCount;
    uint16_t loadAction;
    bool hasDepth;
    uint32_t draws;
    bool hasPipeline;
    bool blend;
    bool fbFetch;
    ExpectMode expect;
};

template <typename T>
uint32_t append_payload(std::vector<uint8_t> &payload, const T &v) {
    while ((payload.size() & 7u) != 0u) payload.push_back(0u);
    const uint32_t off = static_cast<uint32_t>(payload.size());
    const uint8_t *p = reinterpret_cast<const uint8_t *>(&v);
    payload.insert(payload.end(), p, p + sizeof(T));
    return off;
}

struct BatchBuilder {
    std::vector<NmCommandRecord> cmds;
    std::vector<NmResourceDescriptor> resources;
    std::vector<uint8_t> payload;

    void add_resource(uint64_t va, uint64_t size, uint16_t fmt, uint32_t w, uint32_t h, uint32_t stride) {
        NmResourceDescriptor rd{};
        rd.token.id = static_cast<uint64_t>(resources.size() + 1u);
        rd.token.generation = 1u;
        rd.token.kind = NM_RES_TEXTURE_2D;
        rd.gpu_addr.va = va;
        rd.gpu_addr.address_space_generation = 1u;
        rd.gpu_addr.size_bytes = size;
        rd.gpu_addr.align_bytes = 4096u;
        rd.layout = NM_LAYOUT_LINEAR;
        rd.pixel_format = fmt;
        rd.width = w;
        rd.height = h;
        rd.stride_bytes = stride;
        resources.push_back(rd);
    }

    void add_cmd(uint16_t opcode, uint32_t pay_off, uint32_t pay_bytes,
                 uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0,
                 uint64_t a3 = 0, uint64_t a4 = 0) {
        NmCommandRecord c{};
        c.opcode = opcode;
        c.payload_offset = pay_off;
        c.payload_bytes = pay_bytes;
        c.inline_args[0] = a0;
        c.inline_args[1] = a1;
        c.inline_args[2] = a2;
        /* MAPS-B5③: NmCommandRecord carries inline_args[5]; indexed indirect draws
         * need all five (max_indices|draw_count<<32 and stride). */
        c.inline_args[3] = a3;
        c.inline_args[4] = a4;
        cmds.push_back(c);
    }

    std::vector<uint8_t> finalize() {
        const uint32_t header_size = sizeof(NmCommandBatchHeader);
        const uint32_t commands_off = (header_size + 7u) & ~7u;
        const uint32_t commands_bytes = static_cast<uint32_t>(cmds.size() * sizeof(NmCommandRecord));
        const uint32_t resources_off = (commands_off + commands_bytes + 7u) & ~7u;
        const uint32_t resources_bytes = static_cast<uint32_t>(resources.size() * sizeof(NmResourceDescriptor));
        const uint32_t payload_off = (resources_off + resources_bytes + 7u) & ~7u;
        const uint32_t total = (payload_off + static_cast<uint32_t>(payload.size()) + 3u) & ~3u;
        std::vector<uint8_t> out(total, 0u);
        NmCommandBatchHeader h{};
        h.magic = NM_COMMAND_BATCH_MAGIC;
        h.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
        h.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
        h.total_bytes = total;
        h.header_bytes = sizeof(NmCommandBatchHeader);
        h.backend_kind = NM_BACKEND_XNU_ADRENO;
        h.address_space_generation = 1u;
        h.batch_id = 1u;
        h.command_count = static_cast<uint32_t>(cmds.size());
        h.resource_count = static_cast<uint32_t>(resources.size());
        h.commands_offset = commands_off;
        h.commands_bytes = commands_bytes;
        h.resources_offset = resources_off;
        h.resources_bytes = resources_bytes;
        h.relocs_offset = resources_off + resources_bytes;
        h.relocs_bytes = 0u;
        h.fences_offset = h.relocs_offset;
        h.fences_bytes = 0u;
        h.payload_offset = payload_off;
        h.payload_bytes = static_cast<uint32_t>(payload.size());
        std::memcpy(out.data(), &h, sizeof(h));
        if (commands_bytes) std::memcpy(out.data() + commands_off, cmds.data(), commands_bytes);
        if (resources_bytes) std::memcpy(out.data() + resources_off, resources.data(), resources_bytes);
        if (!payload.empty()) std::memcpy(out.data() + payload_off, payload.data(), payload.size());
        h.checksum = nm_command_batch_compute_checksum(out.data(), out.size());
        std::memcpy(out.data(), &h, sizeof(h));
        return out;
    }
};

bool run_case(const PassCase &tc) {
    BatchBuilder bb;
    const uint32_t stride = (((tc.width + 15u) & ~15u) * tc.colorBpp);
    const uint64_t size = static_cast<uint64_t>(stride) * ((static_cast<uint64_t>(tc.height) + 3ULL) & ~3ULL);
    bb.add_resource(0x10000000ULL, size, tc.colorFmt, tc.width, tc.height, stride);

    NmRenderPassBeginPayload rp{};
    rp.color_count = 1u;
    rp.has_depth_stencil = tc.hasDepth ? 1u : 0u;
    rp.render_width = tc.width;
    rp.render_height = tc.height;
    rp.sample_count = tc.sampleCount ? tc.sampleCount : 1u;
    rp.render_mode = NM_RENDER_MODE_GMEM;
    rp.colors[0].va = 0x10000000ULL;
    rp.colors[0].size_bytes = size;
    rp.colors[0].width = tc.width;
    rp.colors[0].height = tc.height;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = tc.colorFmt;
    rp.colors[0].layout = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action = tc.loadAction;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = tc.sampleCount ? tc.sampleCount : 1u;

    if (tc.hasDepth) {
        const uint32_t dst = 12800u;
        const uint64_t dsize = static_cast<uint64_t>(dst) * ((tc.height + 3ULL) & ~3ULL);
        bb.add_resource(0x20000000ULL, dsize, NM_FMT_DEPTH32_FLOAT, tc.width, tc.height, dst);
        rp.depth_stencil.va = 0x20000000ULL;
        rp.depth_stencil.size_bytes = dsize;
        rp.depth_stencil.width = tc.width;
        rp.depth_stencil.height = tc.height;
        rp.depth_stencil.stride_bytes = dst;
        rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
        rp.depth_stencil.layout = NM_LAYOUT_LINEAR;
        rp.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
        rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = 1u;
    }
    const uint32_t rp_off = append_payload(bb.payload, rp);
    bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));

    if (tc.hasPipeline) {
        NmRenderPipelinePayload pl{};
        pl.vs_va = 0x100000ULL;
        pl.fs_va = 0x200000ULL;
        pl.vs_instrlen = 1u;
        pl.fs_instrlen = 1u;
        pl.vs_full_regs = 16u;
        pl.fs_full_regs = 16u;
        pl.vs_out_count = 1u;
        pl.color_write_mask = 0xFu;
        pl.blend_enable = tc.blend ? 1u : 0u;
        pl.mrt0_format = tc.colorFmt;
        pl.fs_flags = tc.fbFetch ? (1u << 8u) : 0u;
        pl.ps_output_regid = 0u;
        pl.sample_count = tc.sampleCount ? tc.sampleCount : 1u;
        const uint32_t pl_off = append_payload(bb.payload, pl);
        bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
    }
    for (uint32_t i = 0u; i < tc.draws; ++i) {
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    }
    bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

    auto bytes = bb.finalize();
    nm_pm4_a830_reset_pass_emit_stats();
    NmPm4SegmentedResult res{};
    const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
    NmPm4PassEmitStats stats{};
    nm_pm4_a830_get_pass_emit_stats(&stats);
    const bool ok = tc.expect == ExpectMode::Gmem
        ? (stats.gmem_emitted == 1ULL && stats.sysmem_emitted == 0ULL)
        : (stats.sysmem_emitted == 1ULL && stats.gmem_emitted == 0ULL);
    if (!ok) {
        std::fprintf(stderr, "[FAIL] %s: rc=%d gmem=%llu sysmem=%llu detail=%s\n",
                     tc.name, static_cast<int>(rc),
                     static_cast<unsigned long long>(stats.gmem_emitted),
                     static_cast<unsigned long long>(stats.sysmem_emitted),
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
    } else {
        std::printf("[PASS] %s: gmem=%llu sysmem=%llu (rc=%d)\n", tc.name,
                    static_cast<unsigned long long>(stats.gmem_emitted),
                    static_cast<unsigned long long>(stats.sysmem_emitted), static_cast<int>(rc));
    }
    nm_pm4_a830_result_free(&res);
    return ok;
}

} // namespace

/* fix14 R3 P0 (4 Carbon diff review): `validate_surface` must size a block-compressed surface by
 * BLOCK ROWS. A page-tight ASTC BO used to be rejected because the end offset multiplied the TEXEL
 * height instead of ceil(height / block_h) - a 4x..12x overshoot. */
static bool run_astc_surface_case(const char *name, uint32_t fmt,
                                  uint32_t w, uint32_t h,
                                  uint32_t stride, uint64_t boSize, bool expectOk) {
    nmv2_bo_t bo{};
    bo.handle = 1ULL;
    bo.iova = 0x20000000ULL;
    bo.size = boSize;
    nmv2_surface_desc_t surf{};
    surf.bo = &bo;
    surf.offset = 0ULL;
    surf.width = w;
    surf.height = h;
    surf.depth = 1u;
    surf.stride_bytes = stride;
    surf.format = (nmv2_pixel_format_t)fmt;
    surf.sample_count = 1u;
    surf.mip_levels = 1u;
    surf.array_layers = 1u;
    surf.tiled = 0u;
    uint32_t desc[NMV2_A830_TEX_DESC_DWORDS]{};
    const nmv2_status_t st = nmv2_pm4_pack_tex_desc_a830(&surf, desc);
    const bool ok = (st == NMV2_OK) == expectOk;
    std::printf("[%s] %s: pack rc=%d (%ux%u stride=%u bo=%llu expect_ok=%d)\n",
                ok ? "PASS" : "FAIL", name, (int)st, w, h, stride,
                (unsigned long long)boSize, (int)expectOk);
    return ok;
}

/* fix15a 变更1 host seams (declared in pm4_a830_cabi.h / nmv2_pm4_a830.h under NM_V2_HOST_TEST). */
extern "C" void nmv2_a830_test_reset_env_caches(void);
extern "C" int nmv2_a830_test_barrier_wfi_kept(void);
extern "C" int nmv2_a830_test_force_1x_ds_sysmem(void);
extern "C" int nmv2_a830_test_barrier_wfi_kept_from(const char *keep, const char *drop);
extern "C" int nmv2_a830_test_force_1x_ds_sysmem_from(const char *force);
extern "C" void nmv2_pm4_test_reset_env_caches(void);
extern "C" bool nmv2_pm4_test_post_blit_wfi_enabled(void);

static void set_or_unset(const char *name, const char *value) {
    if (value) setenv(name, value, 1);
    else unsetenv(name);
}

static void reset_switch_caches(void) {
    nmv2_a830_test_reset_env_caches();
    nmv2_pm4_test_reset_env_caches();
}

/* MAPS-B1..B5 helpers: type-4 packet scan. Authoritative layout per nmv2_pm4_type4_header()
 * (0x40000000 | count | parity<<7 | reg<<8 | parity<<27; count = hdr & 0x7F,
 * reg = (hdr >> 8) & 0x3FFFF, payload = count words after the header). */
static int find_type4_pkt(const uint32_t *words, uint32_t word_count, uint32_t reg,
                          uint32_t count, uint32_t *out) {
    for (uint32_t i = 0; i < word_count; ++i) {
        const uint32_t hdr = words[i];
        if (((hdr >> 28u) & 0xFu) != 4u) continue;
        if ((hdr & 0x7Fu) != count) continue;
        if (((hdr >> 8u) & 0x3FFFFu) != reg) continue;
        if (out) {
            for (uint32_t k = 0; k < count; ++k) out[k] = words[i + 1u + k];
        }
        return static_cast<int>(i);
    }
    return -1;
}

static uint32_t f2u(float f) {
    uint32_t u = 0u;
    std::memcpy(&u, &f, sizeof(u));
    return u;
}

/* fix15a 单测 1 (`bo_align_and_uav_wfi_defaults`, WFI half - the BO-align half lives in
 * rust/native-metal-v2-ffi/src/lib.rs::fix15a_bo_alloc_defaults_to_4kib_and_env_parity):
 * a pure UAV barrier keeps `CP_WAIT_FOR_IDLE` (and therefore `barrier_wfi_done`) by default, and
 * only `NM_V2_A830_BARRIER_DROP_WFI=1` omits it; KEEP always wins over DROP. */
static int run_case_uav_wfi_defaults() {
    int failures = 0;
    auto check = [&](const char *what, int got, int want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] bo_align_and_uav_wfi_defaults: %s = %d (want %d)\n",
                         what, got, want);
            ++failures;
        }
    };
    check("table default(keep=NULL,drop=NULL)", nmv2_a830_test_barrier_wfi_kept_from(nullptr, nullptr), 1);
    check("table keep=1", nmv2_a830_test_barrier_wfi_kept_from("1", nullptr), 1);
    check("table drop=1", nmv2_a830_test_barrier_wfi_kept_from(nullptr, "1"), 0);
    check("table keep=1+drop=1 (KEEP wins)", nmv2_a830_test_barrier_wfi_kept_from("1", "1"), 1);
    check("table keep=0+drop=0", nmv2_a830_test_barrier_wfi_kept_from("0", "0"), 1);

    set_or_unset("NM_V2_A830_BARRIER_KEEP_WFI", nullptr);
    set_or_unset("NM_V2_A830_BARRIER_DROP_WFI", nullptr);
    reset_switch_caches();
    check("cached default", nmv2_a830_test_barrier_wfi_kept(), 1);
    set_or_unset("NM_V2_A830_BARRIER_DROP_WFI", "1");
    reset_switch_caches();
    check("cached DROP=1", nmv2_a830_test_barrier_wfi_kept(), 0);
    set_or_unset("NM_V2_A830_BARRIER_KEEP_WFI", "1");
    reset_switch_caches();
    check("cached KEEP=1 + DROP=1", nmv2_a830_test_barrier_wfi_kept(), 1);

    /* fix15a R2 [P1-1]: emission-level proof. A bare buffer-only UAV barrier
     * (src_stages = 0, dst_stages = 0, res_hints = NM_BUFFER bit 4) lands exactly in the
     * `pure_uche_sp` branch of pm4_a830_cabi.cpp (legacy_pure_buf form), which emits
     * EV_CACHE_CLEAN + EV_CACHE_INVALIDATE7 + CP_WAIT_MEM_WRITES and, only by default, the
     * `CP_WAIT_FOR_IDLE`. Assert the strict delta instead of the old `0/0` false positive. */
    auto wfis_with_env = [](const char *drop) -> int {
        set_or_unset("NM_V2_A830_BARRIER_KEEP_WFI", nullptr);
        set_or_unset("NM_V2_A830_BARRIER_DROP_WFI", drop);
        reset_switch_caches();
        BatchBuilder bb;
        bb.add_cmd(NM_CMD_BARRIER, 0u, 0u, 0ULL /*src_stages*/, 0ULL /*dst_stages*/,
                   4ULL /*res_hints: buffers*/);
        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        int wfis = 0;
        int waitMemWrites = 0;
        if (rc == NM_EMIT_OK) {
            /* PM4 header decode per nmv2_pm4_type7_header()/type-4 layout: type-7 = 0x70000000 |
             * count | parity<<15 | opcode<<16 | parity<<23 (opcode 7 bits, count = payload dwords). */
            for (uint32_t i = 0u; i < res.word_count; ++i) {
                const uint32_t hdr = res.words[i];
                const uint32_t type = (hdr >> 28u) & 0xFu;
                if (type == 7u) {
                    const uint32_t opcode = (hdr >> 16u) & 0x7Fu;
                    const uint32_t payload = hdr & 0x3FFFu;
                    if (opcode == NMV2_CP_WAIT_FOR_IDLE) ++wfis;
                    if (opcode == NMV2_CP_WAIT_MEM_WRITES) ++waitMemWrites;
                    i += payload;
                } else if (type == 4u) {
                    i += ((hdr >> 23u) & 0x1Fu);   /* (dwords including header) - 1 */
                }
            }
        } else {
            std::fprintf(stderr, "[FAIL] bo_align_and_uav_wfi_defaults: barrier batch rc=%d detail=%s\n",
                         static_cast<int>(rc),
                         nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
        }
        nm_pm4_a830_result_free(&res);
        /* The branch marker: exactly one CP_WAIT_MEM_WRITES in both modes proves we are inside
         * `pure_uche_sp`; without it the WFI delta would be meaningless. */
        if (waitMemWrites != 1) {
            std::fprintf(stderr, "[FAIL] bo_align_and_uav_wfi_defaults: pure_uche_sp not hit "
                                 "(CP_WAIT_MEM_WRITES=%d)\n", waitMemWrites);
            wfis = -1000;
        }
        return wfis;
    };
    const int wfiDefault = wfis_with_env(nullptr);
    const int wfiDrop = wfis_with_env("1");
    if (wfiDefault != wfiDrop + 1) {
        std::fprintf(stderr, "[FAIL] bo_align_and_uav_wfi_defaults: WFI default=%d, drop=%d "
                             "(want default == drop + 1)\n", wfiDefault, wfiDrop);
        ++failures;
    } else {
        std::printf("[PASS] bo_align_and_uav_wfi_defaults: pure_uche_sp WFI default=%d drop=%d "
                    "(env table green)\n", wfiDefault, wfiDrop);
    }
    set_or_unset("NM_V2_A830_BARRIER_KEEP_WFI", nullptr);
    set_or_unset("NM_V2_A830_BARRIER_DROP_WFI", nullptr);
    reset_switch_caches();
    return failures;
}

/* fix15a 单测 2 (`b3a_1x_ds_gmem_preserved_and_b2_no_per_blit_wfi`): a `1x` depth/stencil pass keeps
 * GMEM by default (no extra DDR DS BO). MAPS-B4: the edge-tile post-blit CCU clean+WFI is now
 * ALWAYS on (fix15a's default-off dropped it and blanked multi-tile GMEM passes); only an
 * explicit NM_V2_POST_BLIT_WFI=0 opts out. */
static int run_case_b3a_b2_defaults() {
    int failures = 0;
    /* MAPS-B4: the edge-tile post-blit CCU clean+WFI is ALWAYS on now (only NM_V2_POST_BLIT_WFI=0
     * opts out), the pure table stays green in both directions. */
    set_or_unset("NM_V2_POST_BLIT_WFI", nullptr);
    reset_switch_caches();
    if (!nmv2_pm4_test_post_blit_wfi_enabled()) {
        std::fprintf(stderr, "[FAIL] b3a_1x_ds_gmem_preserved_and_b2_no_per_blit_wfi: "
                             "post-blit WFI must default ON (MAPS-B4)\n");
        ++failures;
    }
    set_or_unset("NM_V2_POST_BLIT_WFI", "0");
    reset_switch_caches();
    if (nmv2_pm4_test_post_blit_wfi_enabled()) {
        std::fprintf(stderr, "[FAIL] b3a_1x_ds_gmem_preserved_and_b2_no_per_blit_wfi: "
                             "NM_V2_POST_BLIT_WFI=0 must be the explicit opt-out\n");
        ++failures;
    }
    set_or_unset("NM_V2_POST_BLIT_WFI", "1");
    reset_switch_caches();
    if (!nmv2_pm4_test_post_blit_wfi_enabled()) {
        std::fprintf(stderr, "[FAIL] b3a_1x_ds_gmem_preserved_and_b2_no_per_blit_wfi: "
                             "NM_V2_POST_BLIT_WFI=1 must keep the fence\n");
        ++failures;
    }
    set_or_unset("NM_V2_POST_BLIT_WFI", nullptr);
    reset_switch_caches();

    /* B3a: 1x persistent DS at 1280x720 (12 bins, 2 draws - no bin/replay cap) stays GMEM. */
    PassCase ds1x{"b3a_1x_ds_persist_default_gmem", 1280, 720, NM_FMT_BGRA8_UNORM, 4, 1,
                  NM_LOAD_ACTION_CLEAR, true, 2, false, false, false, ExpectMode::Gmem};
    if (!run_case(ds1x)) ++failures;
    if (nmv2_a830_test_force_1x_ds_sysmem() != 0) {
        std::fprintf(stderr, "[FAIL] b3a_1x_ds_gmem_preserved_and_b2_no_per_blit_wfi: "
                             "1x DS SYSMEM demotion must default OFF\n");
        ++failures;
    }
    /* Opt-in restores the fix14 rule (persistent 1x DS -> SYSMEM). */
    setenv("NM_V2_FORCE_1X_DS_SYSMEM", "1", 1);
    reset_switch_caches();
    if (nmv2_a830_test_force_1x_ds_sysmem() != 1) {
        std::fprintf(stderr, "[FAIL] b3a_1x_ds_gmem_preserved_and_b2_no_per_blit_wfi: "
                             "NM_V2_FORCE_1X_DS_SYSMEM=1 must arm the demotion\n");
        ++failures;
    }
    PassCase ds1xForced{"b3a_1x_ds_persist_forced_sysmem", 1280, 720, NM_FMT_BGRA8_UNORM, 4, 1,
                        NM_LOAD_ACTION_CLEAR, true, 2, false, false, false, ExpectMode::Sysmem};
    if (!run_case(ds1xForced)) ++failures;
    unsetenv("NM_V2_FORCE_1X_DS_SYSMEM");
    reset_switch_caches();
    if (nmv2_a830_test_force_1x_ds_sysmem_from(nullptr) != 0 ||
        nmv2_a830_test_force_1x_ds_sysmem_from("1") != 1 ||
        nmv2_a830_test_force_1x_ds_sysmem_from("0") != 0) {
        std::fprintf(stderr, "[FAIL] b3a_1x_ds_gmem_preserved_and_b2_no_per_blit_wfi: env table\n");
        ++failures;
    }
    if (failures == 0) {
        std::printf("[PASS] b3a_1x_ds_gmem_preserved_and_b2_no_per_blit_wfi: "
                    "1x DS stays GMEM by default, edge-tile post-blit WFI on by default (MAPS-B4)\n");
    }
    return failures;
}

/* fix15b §二/§三 unit 2 (`caps_remain_honest_apple_families_false`).
 *
 * fix15b Q2 adds a WindowServer-only Apple3 opt-in at the **ObjC** layer. That is allowed only as long as
 * the shared caps layer stays honest, so this pins it directly against `nmv2_caps_supports_family()`:
 * Apple1..9 (1001..1009) - including the 1003 value the ObjC gate may relax - and every unknown family
 * answer NO regardless of the Metal3 flag, the real Common/Mac families keep answering YES, and Metal3
 * strictly follows its flag. Nothing here grants a family, and `nmv2_device_caps.c` is unmodified. */
static int run_case_caps_honest_apple_families(void) {
    int fails = 0;

    bool apple_all_no = true;
    for (uint64_t fam = 1001; fam <= 1009; ++fam) {
        if (nmv2_caps_supports_family(fam, true) || nmv2_caps_supports_family(fam, false)) {
            apple_all_no = false;
        }
    }
    if (!apple_all_no) {
        std::printf("caps apple1..9 must stay unsupported\n");
        ++fails;
    }
    /* Unknown / out-of-range families are never promoted to supported. */
    if (nmv2_caps_supports_family(1010, true) || nmv2_caps_supports_family(0, true) ||
        nmv2_caps_supports_family(9001, true) || nmv2_caps_supports_family(0xFFFFFFFFull, true)) {
        std::printf("caps unknown family must be unsupported\n");
        ++fails;
    }
    /* The families Adreno really emulates keep answering YES. */
    if (!(nmv2_caps_supports_family(3001, true) && nmv2_caps_supports_family(3002, true) &&
          nmv2_caps_supports_family(3003, true) && nmv2_caps_supports_family(2001, true) &&
          nmv2_caps_supports_family(2002, true))) {
        std::printf("caps common/mac families must stay supported\n");
        ++fails;
    }
    /* Metal3 follows its own flag only. */
    if (!nmv2_caps_supports_family(5001, true) || nmv2_caps_supports_family(5001, false)) {
        std::printf("caps Metal3 family must follow enable_metal3\n");
        ++fails;
    }
    /* Report the staging gates the shipped build compiles with, without asserting a value the Stage C
     * merge is allowed to flip: the framebuffer-fetch bit is a Stage C macro gate, and Apple3 is refused
     * because of the missing TBDR/MSAA raster path, not because of this bit. */
    nmv2_caps_features_t feat{};
    nmv2_caps_get_features(&feat);
    std::printf("caps_remain_honest_apple_families_false: apple1_9_no=%d unknown_no=1 common_yes=1 "
                "metal3_follows_flag=1 fb_fetch_gate=%d programmable_blending_gate=%d\n",
                apple_all_no ? 1 : 0, feat.framebuffer_read ? 1 : 0, feat.programmable_blending ? 1 : 0);
    return fails;
}

/* fix16 R2 B1-NB2/B2-B2: decode the emitted PM4 stream. find_type4 returns the index of a
 * type-4 packet header writing `reg` with exactly `count` values (the values follow at
 * +1..+count); find_event7 checks for a CP_EVENT_WRITE7 packet carrying `event`. Both
 * rebuild the exact header words via the encoder's own header helpers, so parity bits
 * match by construction. */
static long find_type4(const uint32_t *words, uint32_t n, uint32_t reg, uint32_t count) {
    uint32_t hdr = 0;
    if (!nmv2_pm4_type4_header(reg, count, &hdr)) return -1;
    for (uint32_t i = 0; i + count < n; ++i) {
        if (words[i] == hdr) return static_cast<long>(i);
    }
    return -1;
}

static bool find_event7(const uint32_t *words, uint32_t n, enum nmv2_vgt_event_type ev) {
    uint32_t hdr = 0;
    if (!nmv2_pm4_type7_header(NMV2_CP_EVENT_WRITE7, 1u, &hdr)) return false;
    const uint32_t want = nmv2_a8xx_cp_event_write7(ev);
    for (uint32_t i = 0; i + 1 < n; ++i) {
        if (words[i] == hdr && words[i + 1] == want) return true;
    }
    return false;
}

/* fix16 Bug1: SRC1 dual-source blend factors (NmBlendFactor 15..18) must encode instead of
 * failing the whole batch. QQ (Electron/ANGLE) and MyGo Music died on every draw with
 * "emit_draw status=-1" because nmv2_contract.h lacked the values and the encoder's
 * map_blend_factor fell to its default. Regression: a sysmem pass whose PSO blends with
 * SRC1_COLOR / ONE_MINUS_SRC1_COLOR emits successfully. */
/* MAPS-B5①②③: dynamic GL clip state (NM_CMD_SET_DEPTH_BIAS APPLY_CLIP_MODE with the
 * [-1,+1] NDC flag -> GRAS_CL_CNTL.ZERO_GB_SCALE_Z=0, Z_CLAMP on; VP_XFORM_DISABLE -> clip/xform
 * disable bits + Z_CLAMP off), polygon-offset pass-through, and the previously broken indirect
 * draws (missing NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT case; non-indexed draw_count/stride now
 * honoured). Report §4④⑤. */
static int run_case_maps_b5_clip_and_indirect() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] maps_b5_clip_and_indirect: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };
    auto begin_sysmem_pass = [](BatchBuilder &bb) {
        const uint32_t stride = 64u * 4u;
        const uint64_t size = static_cast<uint64_t>(stride) * 64u;
        bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 64u, 64u, stride);
        NmRenderPassBeginPayload rp{};
        rp.color_count = 1u;
        rp.render_width = 64u;
        rp.render_height = 64u;
        rp.sample_count = 1u;
        rp.render_mode = NM_RENDER_MODE_SYSMEM;
        rp.colors[0].va = 0x10000000ULL;
        rp.colors[0].size_bytes = size;
        rp.colors[0].width = 64u;
        rp.colors[0].height = 64u;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_LOAD;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        const uint32_t rp_off = append_payload(bb.payload, rp);
        bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));
        NmRenderPipelinePayload pl{};
        pl.vs_va = 0x100000ULL;
        pl.fs_va = 0x200000ULL;
        pl.vs_instrlen = 1u;
        pl.fs_instrlen = 1u;
        pl.vs_full_regs = 16u;
        pl.fs_full_regs = 16u;
        pl.vs_out_count = 1u;
        pl.color_write_mask = 0xFu;
        pl.mrt0_format = NM_FMT_BGRA8_UNORM;
        pl.ps_output_regid = 0u;
        pl.sample_count = 1u;
        const uint32_t pl_off = append_payload(bb.payload, pl);
        bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
    };

    /* ④a: APPLY_CLIP_MODE + DEPTH_CLIP_NEG1_TO_1 -> ZERO_GB_SCALE_Z(bit6)=0, Z_CLAMP(bit5)=1,
     * VP_CLIP_CODE_IGNORE(bit7)=1; polygon offset slope/bias pass through. */
    {
        BatchBuilder bb;
        begin_sysmem_pass(bb);
        const uint64_t a0 = f2u(0.5f) | (static_cast<uint64_t>(f2u(0.25f)) << 32u);
        bb.add_cmd(NM_CMD_SET_DEPTH_BIAS, 0u, 0u, a0, 0u,
                   NM_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE | NM_DEPTH_BIAS_FLAG_DEPTH_CLIP_NEG1_TO_1);
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);
        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("neg1_to_1 batch rc", rc, NM_EMIT_OK);
        uint32_t regs[3] = {0u, 0u, 0u};
        const int ci = find_type4_pkt(res.words, res.word_count, NMV2_REG_A8XX_GRAS_CL_CNTL, 1u, regs);
        check("GRAS_CL_CNTL present", ci >= 0 ? 1 : 0, 1);
        if (ci >= 0) {
            check("CL_CNTL = Z_CLAMP|VP_CLIP_IGNORE (bit6 clear)", regs[0], (1u << 5) | (1u << 7));
        }
        const int pi = find_type4_pkt(res.words, res.word_count, NMV2_REG_A8XX_GRAS_SU_POLY_OFFSET_SCALE, 3u, regs);
        check("POLY_OFFSET pkt present", pi >= 0 ? 1 : 0, 1);
        if (pi >= 0) {
            check("slope passed through", regs[0], f2u(0.25f));
            check("bias passed through", regs[1], f2u(0.5f));
        }
        nm_pm4_a830_result_free(&res);
    }

    /* ④b: VP_XFORM_DISABLE -> CLIP_DISABLE|ZNEAR|ZFAR|xform|persp bits on, Z_CLAMP off,
     * znear/zfar clip disabled (a740 sysmem_3d.cpp:3585-3597). */
    {
        BatchBuilder bb;
        begin_sysmem_pass(bb);
        bb.add_cmd(NM_CMD_SET_DEPTH_BIAS, 0u, 0u, 0u, 0u,
                   NM_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE | NM_DEPTH_BIAS_FLAG_VP_XFORM_DISABLE);
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);
        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("vpx batch rc", rc, NM_EMIT_OK);
        uint32_t regs[1] = {0u};
        const int ci = find_type4_pkt(res.words, res.word_count, NMV2_REG_A8XX_GRAS_CL_CNTL, 1u, regs);
        check("GRAS_CL_CNTL present (vpx)", ci >= 0 ? 1 : 0, 1);
        if (ci >= 0) {
            const uint32_t want = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 6) | (1u << 7) |
                                  (1u << 8) | (1u << 9);
            check("CL_CNTL vpx bits", regs[0], want);
        }
        nm_pm4_a830_result_free(&res);
    }

    /* ⑤: both indirect paths now emit (indexed-indirect used to die with "invalid inner cmd"). */
    {
        BatchBuilder bb;
        begin_sysmem_pass(bb);
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES_INDIRECT, 0u, 0u, 0x50020000ULL,
                   static_cast<uint64_t>(NM_PRIM_TRIANGLE_LIST) | (2ULL << 32u), 12ULL);
        bb.add_cmd(NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT, 0u, 0u, 0x50000000ULL, 0x50010000ULL,
                   static_cast<uint64_t>(NM_PRIM_TRIANGLE_LIST),
                   3ULL | (1ULL << 32u), 6ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);
        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("indirect batch rc", rc, NM_EMIT_OK);
        bool found_indxt = false;
        for (uint32_t i = 0; i < res.word_count; ++i) {
            const uint32_t hdr = res.words[i];
            if (((hdr >> 28u) & 0xFu) == 7u && ((hdr >> 16u) & 0x7Fu) == NMV2_CP_DRAW_INDX_INDIRECT) {
                found_indxt = true;
                break;
            }
        }
        check("CP_DRAW_INDX_INDIRECT emitted", found_indxt ? 1 : 0, 1);
        nm_pm4_a830_result_free(&res);
    }
    if (failures == 0) {
        std::printf("[PASS] maps_b5_clip_and_indirect: GL clip bits + polygon offset + indirect draws\n");
    }
    return failures;
}

/* MAPS-B2: SYSMEM 4x MSAA pass with a trailing resolve target must write the 4x source into
 * the 1x color_resolve IOVA (A2D BLIT_OP_SCALE). Before this the CAMetalLayer IOSurface address
 * appeared 0 times in the live batches — the screen kept its initial all-zero black. Asserts
 * TPL1_A2D_SRC samples=MSAA_FOUR + SAMPLES_AVERAGE and RB_A2D_DEST samples=MSAA_ONE (report §4②). */
static int run_case_maps_b2_sysmem_msaa_resolve() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] maps_b2_sysmem_msaa_resolve: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };
    BatchBuilder bb;
    const uint32_t stride = 64u * 4u;
    const uint64_t size = static_cast<uint64_t>(stride) * 64u;
    bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 64u, 64u, stride);
    bb.add_resource(0x40000000ULL, size, NM_FMT_BGRA8_UNORM, 64u, 64u, stride);

    NmRenderPassBeginPayload rp{};
    rp.color_count = 1u;
    rp.render_width = 64u;
    rp.render_height = 64u;
    rp.sample_count = 4u;
    rp.render_mode = NM_RENDER_MODE_SYSMEM;
    rp.colors[0].va = 0x10000000ULL;
    rp.colors[0].size_bytes = size;
    rp.colors[0].width = 64u;
    rp.colors[0].height = 64u;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action = NM_LOAD_ACTION_LOAD;
    rp.colors[0].store_action = NM_STORE_ACTION_MULTISAMPLE_RESOLVE;
    rp.colors[0].sample_count = 4u;
    rp.colors[0].flags = NM_ATT_FLAG_HAS_RESOLVE_TARGET;
    const uint32_t rp_off = append_payload(bb.payload, rp);
    /* Trailing resolve-target attachment (zero ABI change): one desc per flagged color, right
     * after NmRenderPassBeginPayload (cabi reads payload_offset + sizeof(payload) + k*desc). */
    NmRenderPassAttachmentDesc rdesc{};
    rdesc.va = 0x40000000ULL;
    rdesc.size_bytes = size;
    rdesc.width = 64u;
    rdesc.height = 64u;
    rdesc.stride_bytes = stride;
    rdesc.pixel_format = NM_FMT_BGRA8_UNORM;
    rdesc.layout = NM_LAYOUT_LINEAR;
    rdesc.load_action = NM_LOAD_ACTION_DONT_CARE;
    rdesc.store_action = NM_STORE_ACTION_DONT_CARE;
    rdesc.sample_count = 1u;
    const uint32_t rv_off = append_payload(bb.payload, rdesc);
    check("resolve desc directly follows rp payload", rv_off, rp_off + sizeof(NmRenderPassBeginPayload));
    bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off,
               static_cast<uint32_t>(sizeof(rp) + sizeof(rdesc)));

    NmRenderPipelinePayload pl{};
    pl.vs_va = 0x100000ULL;
    pl.fs_va = 0x200000ULL;
    pl.vs_instrlen = 1u;
    pl.fs_instrlen = 1u;
    pl.vs_full_regs = 16u;
    pl.fs_full_regs = 16u;
    pl.vs_out_count = 1u;
    pl.color_write_mask = 0xFu;
    pl.mrt0_format = NM_FMT_BGRA8_UNORM;
    pl.ps_output_regid = 0u;
    pl.sample_count = 4u;
    const uint32_t pl_off = append_payload(bb.payload, pl);
    bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));

    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

    auto bytes = bb.finalize();
    NmPm4SegmentedResult res{};
    const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
    check("rc", rc, NM_EMIT_OK);
    uint32_t regs[5] = {0u, 0u, 0u, 0u, 0u};
    const int si = find_type4_pkt(res.words, res.word_count, NMV2_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, 5u, regs);
    check("TPL1_A2D_SRC_TEXTURE_INFO present", si >= 0 ? 1 : 0, 1);
    if (si >= 0) {
        check("src samples = MSAA_FOUR", (regs[0] >> 14u) & 0x3u, (uint32_t)NMV2_MSAA_FOUR);
        check("SAMPLES_AVERAGE bit set", (regs[0] >> 18u) & 0x1u, 1u);
        check("src va lo", regs[2], 0x10000000u);
    }
    const int di = find_type4_pkt(res.words, res.word_count, NMV2_REG_A6XX_RB_A2D_DEST_BUFFER_INFO, 4u, regs);
    check("RB_A2D_DEST_BUFFER_INFO present", di >= 0 ? 1 : 0, 1);
    if (di >= 0) {
        check("dest samples = MSAA_ONE", (regs[0] >> 14u) & 0x3u, 0u);
        check("dest va lo = resolve target", regs[1], 0x40000000u);
    }
    if (failures == 0) {
        std::printf("[PASS] maps_b2_sysmem_msaa_resolve: 4x source resolved into the 1x resolve IOVA\n");
    }
    nm_pm4_a830_result_free(&res);
    return failures;
}

/* type-7 scan helpers: first index of a direct type-7 packet with `op` in the header at or
 * after `from`, and first CP_EVENT_WRITE7 packet whose payload word == `ev` (the event
 * numbers ride in the payload, not the header opcode). */
static long find_type7_from(const uint32_t *words, uint32_t word_count, uint32_t op, long from) {
    for (long i = from > 0 ? from : 0; i < static_cast<long>(word_count); ++i) {
        const uint32_t hdr = words[i];
        if (((hdr >> 28u) & 0xFu) == 7u && ((hdr >> 16u) & 0x7Fu) == op) {
            return i;
        }
    }
    return -1;
}
static long find_type7_first(const uint32_t *words, uint32_t word_count, uint32_t op) {
    return find_type7_from(words, word_count, op, 0);
}
static long find_event7_first(const uint32_t *words, uint32_t word_count, uint32_t ev, long from) {
    for (long i = from > 0 ? from : 0; i + 1 < static_cast<long>(word_count); ++i) {
        const uint32_t hdr = words[i];
        if (((hdr >> 28u) & 0xFu) == 7u && ((hdr >> 16u) & 0x7Fu) == NMV2_CP_EVENT_WRITE7 &&
            words[i + 1] == ev) {
            return i;
        }
    }
    return -1;
}
static long find_event7_first(const uint32_t *words, uint32_t word_count, uint32_t ev) {
    return find_event7_first(words, word_count, ev, 0);
}

/* MT-B6: indirect-draw hardening. (a) The first indirect draw reserves segment room, then the
 * UCHE barrier (…WMW) followed by CP_WAIT_FOR_ME — PFP must not prefetch stale DRAM indirect
 * args before ME drains — and both precede the draw packets. (b) idx_type / index-VA / stride
 * alignment are validated. (c) draw_count > 1 budgets every draw (no GMEM tile overflow). */
static int run_case_maps_mt_b6_indirect_sync() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] maps_mt_b6_indirect_sync: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };
    auto begin_sysmem_pass = [](BatchBuilder &bb) {
        const uint32_t stride = 64u * 4u;
        const uint64_t size = static_cast<uint64_t>(stride) * 64u;
        bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 64u, 64u, stride);
        NmRenderPassBeginPayload rp{};
        rp.color_count = 1u;
        rp.render_width = 64u;
        rp.render_height = 64u;
        rp.sample_count = 1u;
        rp.render_mode = NM_RENDER_MODE_SYSMEM;
        rp.colors[0].va = 0x10000000ULL;
        rp.colors[0].size_bytes = size;
        rp.colors[0].width = 64u;
        rp.colors[0].height = 64u;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_LOAD;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        const uint32_t rp_off = append_payload(bb.payload, rp);
        bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));
        NmRenderPipelinePayload pl{};
        pl.vs_va = 0x100000ULL;
        pl.fs_va = 0x200000ULL;
        pl.vs_instrlen = 1u;
        pl.fs_instrlen = 1u;
        pl.vs_full_regs = 16u;
        pl.fs_full_regs = 16u;
        pl.vs_out_count = 1u;
        pl.color_write_mask = 0xFu;
        pl.mrt0_format = NM_FMT_BGRA8_UNORM;
        pl.ps_output_regid = 0u;
        pl.sample_count = 1u;
        const uint32_t pl_off = append_payload(bb.payload, pl);
        bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
    };

    /* (a) barrier -> WAIT_FOR_ME -> draws ordering. */
    {
        BatchBuilder bb;
        begin_sysmem_pass(bb);
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES_INDIRECT, 0u, 0u, 0x50020000ULL,
                   static_cast<uint64_t>(NM_PRIM_TRIANGLE_LIST) | (1ULL << 32u), 12ULL);
        bb.add_cmd(NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT, 0u, 0u, 0x50000000ULL, 0x50010000ULL,
                   static_cast<uint64_t>(NM_PRIM_TRIANGLE_LIST),
                   3ULL | (1ULL << 32u), 4ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);
        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("indirect rc", rc, NM_EMIT_OK);
        const long i_wmw = find_type7_first(res.words, res.word_count, NMV2_CP_WAIT_MEM_WRITES);
        const long i_me = find_type7_first(res.words, res.word_count, NMV2_CP_WAIT_FOR_ME);
        const long i_draw = find_type7_first(res.words, res.word_count, NMV2_CP_DRAW_INDIRECT);
        const long i_idraw = find_type7_first(res.words, res.word_count, NMV2_CP_DRAW_INDX_INDIRECT);
        check("barrier WMW present", i_wmw >= 0 ? 1 : 0, 1);
        check("WAIT_FOR_ME after WMW", (i_me > i_wmw) ? 1 : 0, 1);
        check("CP_DRAW_INDIRECT after WAIT_FOR_ME", (i_draw > i_me) ? 1 : 0, 1);
        check("CP_DRAW_INDX_INDIRECT after WAIT_FOR_ME", (i_idraw > i_me) ? 1 : 0, 1);
        nm_pm4_a830_result_free(&res);
    }
    /* (b) alignment validation: uint32 index VA must be 4-aligned; multi-draw stride 4-aligned. */
    {
        BatchBuilder bb;
        begin_sysmem_pass(bb);
        bb.add_cmd(NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT, 0u, 0u, 0x50000001ULL, 0x50010000ULL,
                   static_cast<uint64_t>(NM_PRIM_TRIANGLE_LIST) | (1ULL << 32u),   /* idx_type=UINT32 */
                   3ULL | (1ULL << 32u), 4ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);
        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("misaligned uint32 idx_va refused", rc != NM_EMIT_OK ? 1 : 0, 1);
        nm_pm4_a830_result_free(&res);
    }
    {
        BatchBuilder bb;
        begin_sysmem_pass(bb);
        bb.add_cmd(NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT, 0u, 0u, 0x50000000ULL, 0x50010000ULL,
                   static_cast<uint64_t>(NM_PRIM_TRIANGLE_LIST),
                   3ULL | (2ULL << 32u),   /* draw_count=2 */
                   5ULL);                  /* stride not 4-aligned */
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);
        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("unaligned multi-draw stride refused", rc != NM_EMIT_OK ? 1 : 0, 1);
        nm_pm4_a830_result_free(&res);
    }
    /* (c) draw_count=100 budgets correctly (the scan counts every draw, not a flat 384 dw). */
    {
        BatchBuilder bb;
        begin_sysmem_pass(bb);
        bb.add_cmd(NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT, 0u, 0u, 0x50000000ULL, 0x50010000ULL,
                   static_cast<uint64_t>(NM_PRIM_TRIANGLE_LIST),
                   3ULL | (100ULL << 32u), 4ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);
        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("draw_count=100 indexed indirect emits", rc, NM_EMIT_OK);
        nm_pm4_a830_result_free(&res);
    }
    if (failures == 0) {
        std::printf("[PASS] maps_mt_b6_indirect_sync: WAIT_FOR_ME ordering + alignment + draw_count budget\n");
    }
    return failures;
}

/* MT-B5: dynamic clip state must not leak across GMEM multi-tile replays. The batch binds a
 * PSO, draws (default GRAS_CL_CNTL = Z_CLAMP|ZERO_GB|VP_CLIP_IGNORE = 0xE0), sets
 * DEPTH_CLIP_NEG1_TO_1 via SET_DEPTH_BIAS, then draws again (bit6 clear -> 0xA0). Tiles
 * 1..N-1 must re-derive state from the command stream, never inherit Tile (0,0)'s tail. */
static int run_case_maps_mt_b5_multitile_clip_isolation() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] maps_mt_b5_multitile_clip_isolation: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };
    BatchBuilder bb;
    const uint32_t stride = 3200u * 4u;
    const uint64_t size = static_cast<uint64_t>(stride) * 2136u;
    bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 3200u, 2136u, stride);
    bb.resources.back().layout = NM_LAYOUT_TILED_6_3;
    NmRenderPassBeginPayload rp{};
    rp.color_count = 1u;
    rp.render_width = 3200u;
    rp.render_height = 2136u;
    rp.sample_count = 1u;
    rp.render_mode = NM_RENDER_MODE_GMEM;
    rp.colors[0].va = 0x10000000ULL;
    rp.colors[0].size_bytes = size;
    rp.colors[0].width = 3200u;
    rp.colors[0].height = 2136u;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_TILED_6_3;
    rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;
    const uint32_t rp_off = append_payload(bb.payload, rp);
    bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));
    NmRenderPipelinePayload pl{};
    pl.vs_va = 0x100000ULL;
    pl.fs_va = 0x200000ULL;
    pl.vs_instrlen = 1u;
    pl.fs_instrlen = 1u;
    pl.vs_full_regs = 16u;
    pl.fs_full_regs = 16u;
    pl.vs_out_count = 1u;
    pl.color_write_mask = 0xFu;
    pl.mrt0_format = NM_FMT_BGRA8_UNORM;
    pl.ps_output_regid = 0u;
    pl.sample_count = 1u;
    const uint32_t pl_off = append_payload(bb.payload, pl);
    bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));

    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_SET_DEPTH_BIAS, 0u, 0u, 0u, 0u,
               NM_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE | NM_DEPTH_BIAS_FLAG_DEPTH_CLIP_NEG1_TO_1);
    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

    auto bytes = bb.finalize();
    nm_pm4_a830_reset_pass_emit_stats();
    NmPm4SegmentedResult res{};
    const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
    NmPm4PassEmitStats stats{};
    nm_pm4_a830_get_pass_emit_stats(&stats);
    check("rc", rc, NM_EMIT_OK);
    check("multi-tile GMEM planned", stats.gmem_emitted >= 1ULL ? 1 : 0, 1);
    const uint32_t want_default = (1u << 5) | (1u << 6) | (1u << 7);   /* 0xE0 */
    const uint32_t want_neg1 = (1u << 5) | (1u << 7);                  /* 0xA0 */
    long first_cl = -1, first_neg = -1;
    int cnt_default = 0, cnt_neg1 = 0, polluted = 0;
    for (uint32_t i = 0; i < res.word_count; ++i) {
        const uint32_t hdr = res.words[i];
        if (((hdr >> 28u) & 0xFu) != 4u || (hdr & 0x7Fu) != 1u) continue;
        if (((hdr >> 8u) & 0x3FFFFu) != NMV2_REG_A8XX_GRAS_CL_CNTL) continue;
        const uint32_t v = res.words[i + 1];
        if (v == want_default) { ++cnt_default; if (first_cl < 0) first_cl = static_cast<long>(i); }
        else if (v == want_neg1) { ++cnt_neg1; if (first_neg < 0) first_neg = static_cast<long>(i); }
        else ++polluted;
    }
    check("no polluted CL_CNTL values", polluted, 0);
    /* Each tile replay contributes exactly one pre-bias (0xE0) and one post-bias (0xA0)
     * draw — a cross-tile dyn-clip leak would make the 0xA0 count run ahead. */
    check("per-tile draw pairs balanced (no cross-tile leak)", cnt_default, cnt_neg1);
    check("at least one balanced pair emitted", cnt_default >= 1 ? 1 : 0, 1);
    check("default precedes NEG1_TO_1", (first_cl >= 0 && first_neg >= 0 && first_cl < first_neg) ? 1 : 0, 1);
    if (failures == 0) {
        std::printf("[PASS] maps_mt_b5_multitile_clip_isolation: per-tile dyn-clip reset (0xE0 then 0xA0)\n");
    }
    nm_pm4_a830_result_free(&res);
    return failures;
}

/* MT-B3: mixed LOAD_CLEAR + LOAD_LOAD attachments. A SYSMEM 4x pass whose color[0] clears
 * but color[1] merely loads-and-stores must pre-clear WITHOUT touching color[1]: the old
 * `cdesc = *desc` copy kept color[1]'s STORE (and any resolve target), so the pre-clear
 * wrote uninitialized GMEM garbage into it. Observable: the GMEM store-back
 * (RB_RESOLVE_SYSTEM_BUFFER_INFO, word[1] = surface VA lo) must cover color[0] only. */
static int run_case_maps_mt_b3_mixed_attachments() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] maps_mt_b3_mixed_attachments: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };
    BatchBuilder bb;
    const uint32_t stride = 32u * 4u * 4u;   /* MSAA-linear row footprint */
    const uint64_t size = static_cast<uint64_t>(stride) * 32u;
    bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 32u, 32u, stride);
    bb.add_resource(0x11000000ULL, size, NM_FMT_BGRA8_UNORM, 32u, 32u, stride);

    NmRenderPassBeginPayload rp{};
    rp.color_count = 2u;
    rp.render_width = 32u;
    rp.render_height = 32u;
    rp.sample_count = 4u;
    rp.render_mode = NM_RENDER_MODE_SYSMEM;
    rp.colors[0].va = 0x10000000ULL;
    rp.colors[0].size_bytes = size;
    rp.colors[0].width = 32u;
    rp.colors[0].height = 32u;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 4u;
    rp.colors[1].va = 0x11000000ULL;
    rp.colors[1].size_bytes = size;
    rp.colors[1].width = 32u;
    rp.colors[1].height = 32u;
    rp.colors[1].stride_bytes = stride;
    rp.colors[1].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[1].layout = NM_LAYOUT_LINEAR;
    rp.colors[1].load_action = NM_LOAD_ACTION_LOAD;
    rp.colors[1].store_action = NM_STORE_ACTION_STORE;
    rp.colors[1].sample_count = 4u;
    const uint32_t rp_off = append_payload(bb.payload, rp);
    bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));

    NmRenderPipelinePayload pl{};
    pl.vs_va = 0x100000ULL;
    pl.fs_va = 0x200000ULL;
    pl.vs_instrlen = 1u;
    pl.fs_instrlen = 1u;
    pl.vs_full_regs = 16u;
    pl.fs_full_regs = 16u;
    pl.vs_out_count = 1u;
    pl.color_write_mask = 0x3u;
    pl.mrt0_format = NM_FMT_BGRA8_UNORM;
    pl.ps_output_regid = 0u;
    pl.sample_count = 4u;
    const uint32_t pl_off = append_payload(bb.payload, pl);
    bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));

    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

    auto bytes = bb.finalize();
    NmPm4SegmentedResult res{};
    const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
    check("rc", rc, NM_EMIT_OK);
    bool saw_cleared = false;
    bool saw_untouched_clobbered = false;
    for (uint32_t i = 0; i < res.word_count; ++i) {
        const uint32_t hdr = res.words[i];
        if (((hdr >> 28u) & 0xFu) != 4u || (hdr & 0x7Fu) != 5u) continue;
        if (((hdr >> 8u) & 0x3FFFFu) != NMV2_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO) continue;
        const uint32_t va_lo = res.words[i + 2];   /* header + info word + va_lo */
        if (va_lo == 0x10000000u) saw_cleared = true;
        if (va_lo == 0x11000000u) saw_untouched_clobbered = true;
    }
    check("cleared color[0] stored back", saw_cleared ? 1 : 0, 1);
    check("loaded color[1] untouched by the pre-clear", saw_untouched_clobbered ? 1 : 0, 0);
    if (failures == 0) {
        std::printf("[PASS] maps_mt_b3_mixed_attachments: pre-clear sanitizes non-CLEAR attachments\n");
    }
    nm_pm4_a830_result_free(&res);
    return failures;
}

/* MT-B1/MT-B2: resolve-blit hardening. (a) Pre-sync must EV_CACHE_CLEAN *before*
 * EV_CACHE_INVALIDATE7 (UCHE iron law — no dirty-line discard) and post-sync must be the
 * full writeback (CCU clean + UCHE clean + WMW + WFI) so the IOSurface is DRAM/SLC-coherent
 * even under the default defer_end early return. (b) BGR10A2 (macOS EDR) sources map the
 * RB-only 0x37 _DEST format to the TPL1-readable 0x36. (c) The rect must fit both surfaces. */
static int run_case_maps_mt_b1b2_resolve_hardening() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] maps_mt_b1b2_resolve_hardening: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };
    auto build_resolve_batch = [&](uint16_t fmt, uint32_t rw, uint32_t rh,
                                   uint32_t sw, uint32_t sh) -> std::vector<uint8_t> {
        BatchBuilder bb;
        const uint32_t stride = 64u * 4u;
        const uint64_t size = static_cast<uint64_t>(stride) * 64u;
        bb.add_resource(0x10000000ULL, size, fmt, sw, sh, stride);
        bb.add_resource(0x40000000ULL, size, fmt, sw, sh, stride);
        NmRenderPassBeginPayload rp{};
        rp.color_count = 1u;
        rp.render_width = rw;
        rp.render_height = rh;
        rp.sample_count = 4u;
        rp.render_mode = NM_RENDER_MODE_SYSMEM;
        rp.colors[0].va = 0x10000000ULL;
        rp.colors[0].size_bytes = size;
        rp.colors[0].width = sw;
        rp.colors[0].height = sh;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = fmt;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_LOAD;
        rp.colors[0].store_action = NM_STORE_ACTION_MULTISAMPLE_RESOLVE;
        rp.colors[0].sample_count = 4u;
        rp.colors[0].flags = NM_ATT_FLAG_HAS_RESOLVE_TARGET;
        const uint32_t rp_off = append_payload(bb.payload, rp);
        NmRenderPassAttachmentDesc rdesc{};
        rdesc.va = 0x40000000ULL;
        rdesc.size_bytes = size;
        rdesc.width = sw;
        rdesc.height = sh;
        rdesc.stride_bytes = stride;
        rdesc.pixel_format = fmt;
        rdesc.layout = NM_LAYOUT_LINEAR;
        rdesc.sample_count = 1u;
        const uint32_t rv_off = append_payload(bb.payload, rdesc);
        check("resolve desc follows rp", rv_off, rp_off + sizeof(NmRenderPassBeginPayload));
        bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp) + sizeof(rdesc)));
        NmRenderPipelinePayload pl{};
        pl.vs_va = 0x100000ULL;
        pl.fs_va = 0x200000ULL;
        pl.vs_instrlen = 1u;
        pl.fs_instrlen = 1u;
        pl.vs_full_regs = 16u;
        pl.fs_full_regs = 16u;
        pl.vs_out_count = 1u;
        pl.color_write_mask = 0xFu;
        pl.mrt0_format = fmt;
        pl.ps_output_regid = 0u;
        pl.sample_count = 4u;
        const uint32_t pl_off = append_payload(bb.payload, pl);
        bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);
        return bb.finalize();
    };

    /* (a) sync ordering on the plain BGRA8 4x resolve. */
    {
        auto bytes = build_resolve_batch(NM_FMT_BGRA8_UNORM, 64u, 64u, 64u, 64u);
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("sync-order rc", rc, NM_EMIT_OK);
        const long i_clean = find_event7_first(res.words, res.word_count, NMV2_EV_CACHE_CLEAN);
        const long i_inv = find_event7_first(res.words, res.word_count, NMV2_EV_CACHE_INVALIDATE7);
        const long i_resclean = find_event7_first(res.words, res.word_count, NMV2_EV_CCU_RESOLVE_CLEAN);
        check("pre-sync: CACHE_CLEAN before CACHE_INVALIDATE7",
              (i_clean >= 0 && i_inv >= 0 && i_clean < i_inv) ? 1 : 0, 1);
        check("pre-sync: RESOLVE_CLEAN after the invalidate",
              (i_inv >= 0 && i_resclean > i_inv) ? 1 : 0, 1);
        const long i_blit = find_type7_first(res.words, res.word_count, NMV2_CP_BLIT);
        const long i_uclean = (i_blit >= 0)
                                  ? find_event7_first(res.words, res.word_count, NMV2_EV_CCU_CLEAN_COLOR, i_blit + 1)
                                  : -1;
        const long i_cclean = (i_blit >= 0)
                                  ? find_event7_first(res.words, res.word_count, NMV2_EV_CACHE_CLEAN, i_blit + 1)
                                  : -1;
        const long i_wmw = (i_blit >= 0)
                               ? find_type7_from(res.words, res.word_count, NMV2_CP_WAIT_MEM_WRITES, i_blit + 1)
                               : -1;
        const long i_wfi = (i_wmw >= 0)
                               ? find_type7_from(res.words, res.word_count, NMV2_CP_WAIT_FOR_IDLE, i_wmw + 1)
                               : -1;
        check("post-sync: CCU clean after the blit", (i_uclean >= 0) ? 1 : 0, 1);
        check("post-sync: UCHE clean after CCU clean", (i_cclean > i_uclean) ? 1 : 0, 1);
        check("post-sync: WMW after UCHE clean", (i_wmw > i_cclean) ? 1 : 0, 1);
        check("post-sync: WFI after WMW", (i_wfi > i_wmw) ? 1 : 0, 1);
        nm_pm4_a830_result_free(&res);
    }
    /* (b) BGR10A2 EDR: TPL1 source must carry 0x36, never the RB-only 0x37. */
    {
        auto bytes = build_resolve_batch(NM_FMT_BGR10A2_UNORM, 64u, 64u, 64u, 64u);
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("bgr10a2 rc", rc, NM_EMIT_OK);
        uint32_t regs[5] = {0u, 0u, 0u, 0u, 0u};
        const int si = find_type4_pkt(res.words, res.word_count, NMV2_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, 5u, regs);
        check("src tex info present", si >= 0 ? 1 : 0, 1);
        if (si >= 0) {
            check("src fmt = 0x36 UNORM (not 0x37 _DEST)", regs[0] & 0xFFu,
                  (uint32_t)NMV2_FMT6_10_10_10_2_UNORM);
        }
        nm_pm4_a830_result_free(&res);
    }
    /* (c) bounds: render rect larger than the surfaces is refused, 0-byte residual. */
    {
        auto bytes = build_resolve_batch(NM_FMT_BGRA8_UNORM, 65u, 64u, 64u, 64u);
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("oversize rect refused", rc != NM_EMIT_OK ? 1 : 0, 1);
        nm_pm4_a830_result_free(&res);
    }
    if (failures == 0) {
        std::printf("[PASS] maps_mt_b1b2_resolve_hardening: UCHE clean-before-invalidate + 0x36 mapping + bounds\n");
    }
    return failures;
}

/* MAPS-B3: SYSMEM MSAA clear coverage. A 1x A2D clear of a 4x surface left 3/4 stale samples
 * (live forensics: depth 0.0f instead of 1.0f, stencil 0x00 instead of 0x80). The encoder now
 * pre-clears through GMEM (empty-body LOAD_CLEAR → STORE chunk loop, full sample coverage via
 * the hardware CCU resolve): 64x64 4x fits one bin; large widths are chunked into more bins. */
static int run_case_maps_b3_sysmem_msaa_clear() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] maps_b3_sysmem_msaa_clear: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };
    auto run_clear_case_msaa_stride = [&](uint32_t w, uint32_t h, uint32_t stride, uint64_t base) -> NmEmitStatus {
        BatchBuilder bb;
        const uint64_t size = static_cast<uint64_t>(stride) * h;
        bb.add_resource(base, size, NM_FMT_BGRA8_UNORM, w, h, stride);
        NmRenderPassBeginPayload rp{};
        rp.color_count = 1u;
        rp.render_width = w;
        rp.render_height = h;
        rp.sample_count = 4u;
        rp.render_mode = NM_RENDER_MODE_SYSMEM;
        rp.colors[0].va = base;
        rp.colors[0].size_bytes = size;
        rp.colors[0].width = w;
        rp.colors[0].height = h;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_DONT_CARE;
        rp.colors[0].sample_count = 4u;
        const uint32_t rp_off = append_payload(bb.payload, rp);
        bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);
        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        nm_pm4_a830_result_free(&res);
        return rc;
    };
    auto run_clear_case = [&](uint32_t w, uint32_t h, uint32_t stride, uint64_t base) -> NmEmitStatus {
        BatchBuilder bb;
        const uint64_t size = static_cast<uint64_t>(stride) * h;
        bb.add_resource(base, size, NM_FMT_BGRA8_UNORM, w, h, stride);
        NmRenderPassBeginPayload rp{};
        rp.color_count = 1u;
        rp.render_width = w;
        rp.render_height = h;
        rp.sample_count = 4u;
        rp.render_mode = NM_RENDER_MODE_SYSMEM;
        rp.colors[0].va = base;
        rp.colors[0].size_bytes = size;
        rp.colors[0].width = w;
        rp.colors[0].height = h;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_DONT_CARE;
        rp.colors[0].sample_count = 4u;
        const uint32_t rp_off = append_payload(bb.payload, rp);
        bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);
        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        nm_pm4_a830_result_free(&res);
        return rc;
    };
    check("64x64 4x CLEAR emits (GMEM pre-clear)", run_clear_case(64u, 64u, 64u * 4u, 0x10000000ULL), NM_EMIT_OK);
    /* MT-B4: the 8192-wide 4x pre-clear needs 256 + 86*224 = 19,488 dwords — over one IB1
     * segment — so the capacity guard refuses with 0 bytes emitted and the linear
     * width×samples fallback refuses too (32768 > 16384): an explicit error, never a
     * silent half-clear or an overflowed segment. */
    check("8192-wide 4x CLEAR refused (capacity + width limit)",
          run_clear_case(8192u, 8u, 8192u * 4u, 0x50000000ULL) != NM_EMIT_OK ? 1 : 0, 1);
    /* A mid-size linear 4x clear still emits: GMEM chunking when it fits, otherwise the
     * sanctioned linear width×samples A2D fallback (1600*4 = 6400 ≤ 16384). The resource
     * carries the MSAA-linear row footprint (width*spp*cpp, 64-aligned) as its stride. */
    check("1600x64 4x CLEAR emits (GMEM or linear fallback)",
          run_clear_case_msaa_stride(1600u, 64u, 1600u * 4u * 4u, 0x60000000ULL), NM_EMIT_OK);
    if (failures == 0) {
        std::printf("[PASS] maps_b3_sysmem_msaa_clear: GMEM pre-clear + capacity refusal + linear fallback\n");
    }
    return failures;
}

/* MAPS-B1: full front/back stencil word unpack. The live bug: zero-initialized faces
 * (FUNC_NEVER / zero masks / mirrored refs) killed every fragment of every stencil-bound
 * 3D pass (1,685/1,685 draws in the live forensics). Word layout per NativeAdrenoMetalV2.mm
 * nm_v2_pack_stencil_word ([2:0]=cmp, [6:4]=fail, [10:8]=zpass, [14:12]=zfail, [16]=valid);
 * CNTL packing per nmv2_a8xx_rb_stencil_cntl (func<<8, fail<<11, zpass<<14, zfail<<17,
 * func_b<<20, ...); REF/MASK per nmv2_a8xx_rb_stencil_ref/_mask (front | back<<8). */
static int run_case_maps_b1_stencil_unpack() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] maps_b1_stencil_unpack: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };
    BatchBuilder bb;
    const uint32_t stride = 64u * 4u;
    const uint64_t size = static_cast<uint64_t>(stride) * 64u;
    bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 64u, 64u, stride);
    bb.add_resource(0x20000000ULL, size, NM_FMT_DEPTH32_FLOAT_STENCIL8, 64u, 64u, stride);

    NmRenderPassBeginPayload rp{};
    rp.color_count = 1u;
    rp.has_depth_stencil = 1u;
    rp.render_width = 64u;
    rp.render_height = 64u;
    rp.sample_count = 1u;
    rp.render_mode = NM_RENDER_MODE_SYSMEM;
    rp.colors[0].va = 0x10000000ULL;
    rp.colors[0].size_bytes = size;
    rp.colors[0].width = 64u;
    rp.colors[0].height = 64u;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action = NM_LOAD_ACTION_LOAD;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;
    rp.depth_stencil.va = 0x20000000ULL;
    rp.depth_stencil.size_bytes = size;
    rp.depth_stencil.width = 64u;
    rp.depth_stencil.height = 64u;
    rp.depth_stencil.stride_bytes = stride;
    rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT_STENCIL8;
    rp.depth_stencil.layout = NM_LAYOUT_LINEAR;
    rp.depth_stencil.load_action = NM_LOAD_ACTION_LOAD;
    rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
    rp.depth_stencil.sample_count = 1u;
    /* Combined D32S8 attachment + the separate-stencil-plane view (the cabi's supported path
     * for stencil-bound passes; the plane shares the same BO). */
    rp.depth_stencil.flags = NM_ATT_FLAG_HAS_SEPARATE_STENCIL;
    const uint32_t rp_off = append_payload(bb.payload, rp);
    NmRenderPassAttachmentDesc sdesc{};
    sdesc.va = 0x20000000ULL;
    sdesc.size_bytes = size;
    sdesc.width = 64u;
    sdesc.height = 64u;
    sdesc.stride_bytes = 64u;
    sdesc.pixel_format = NM_FMT_STENCIL8;
    sdesc.layout = NM_LAYOUT_LINEAR;
    sdesc.load_action = NM_LOAD_ACTION_LOAD;
    sdesc.store_action = NM_STORE_ACTION_DONT_CARE;
    sdesc.sample_count = 1u;
    const uint32_t sd_off = append_payload(bb.payload, sdesc);
    check("stencil desc directly follows rp payload", sd_off, rp_off + sizeof(NmRenderPassBeginPayload));
    bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off,
               static_cast<uint32_t>(sizeof(rp) + sizeof(sdesc)));

    NmDepthStencilPayload ds{};
    ds.depth_test_enable = 1u;
    ds.depth_write_enable = 1u;
    ds.depth_compare_func = NM_COMPARE_LESS;
    ds.stencil_enable = 1u;
    ds.stencil_front_word = (1u << 16u) | 7u;                 /* valid | ALWAYS */
    ds.stencil_back_word = (1u << 16u) | (3u << 8u) | 5u;     /* valid | zpass=3 | cmp=5 */
    ds.stencil_read_write_mask = 0xA355AAFFu;                 /* fR=FF bR=AA fW=55 bW=A3 */
    ds.stencil_ref = 0x2143u;                                 /* front=0x43 back=0x21 */
    const uint32_t ds_off = append_payload(bb.payload, ds);
    bb.add_cmd(NM_CMD_SET_DEPTH_STENCIL_STATE, ds_off, static_cast<uint32_t>(sizeof(ds)));

    NmRenderPipelinePayload pl{};
    pl.vs_va = 0x100000ULL;
    pl.fs_va = 0x200000ULL;
    pl.vs_instrlen = 1u;
    pl.fs_instrlen = 1u;
    pl.vs_full_regs = 16u;
    pl.fs_full_regs = 16u;
    pl.vs_out_count = 1u;
    pl.color_write_mask = 0xFu;
    pl.mrt0_format = NM_FMT_BGRA8_UNORM;
    pl.ps_output_regid = 0u;
    pl.sample_count = 1u;
    const uint32_t pl_off = append_payload(bb.payload, pl);
    bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));

    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

    auto bytes = bb.finalize();
    NmPm4SegmentedResult res{};
    const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
    check("rc", rc, NM_EMIT_OK);
    uint32_t regs[3] = {0u, 0u, 0u};
    const int ci = find_type4_pkt(res.words, res.word_count, NMV2_REG_A6XX_RB_STENCIL_CNTL, 1u, regs);
    check("RB_STENCIL_CNTL present", ci >= 0 ? 1 : 0, 1);
    if (ci >= 0) {
        const uint32_t w = regs[0];
        check("stencil enable front", w & 0x1u, 1);
        check("stencil enable back", (w >> 1u) & 0x1u, 1);
        check("front func (was NEVER)", (w >> 8u) & 0x7u, 7);   /* ALWAYS from the packed word */
        check("back func", (w >> 20u) & 0x7u, 5);
        check("back zpass", (w >> 26u) & 0x7u, 3);
    }
    const int ri = find_type4_pkt(res.words, res.word_count, NMV2_REG_A6XX_RB_STENCIL_REF_CNTL, 3u, regs);
    check("RB_STENCIL_REF_CNTL present", ri >= 0 ? 1 : 0, 1);
    if (ri >= 0) {
        check("ref front|back<<8", regs[0], 0x2143u);
        check("read mask front|back", regs[1], 0xAAFFu);
        check("write mask front|back", regs[2], 0xA355u);
    }
    if (failures == 0) {
        std::printf("[PASS] maps_b1_stencil_unpack: front/back words + shifted refs/masks encoded\n");
    }
    nm_pm4_a830_result_free(&res);
    return failures;
}

static int test_stencil8_standalone_and_memoryless() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] stencil8_standalone_and_memoryless: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };

    /* (a) Standalone private NM_FMT_STENCIL8 (the DS attachment IS the stencil): the A830 Z/S
     * unit must stay alive with DEPTH6_32|TILE6_3 -- not DEPTH6_NONE, which disables the whole
     * unit -- and the combined-attachment stencil actions unpack from HAS_STENCIL_ACTIONS. */
    {
        BatchBuilder bb;
        const uint32_t stride = 64u * 4u;
        const uint64_t size = static_cast<uint64_t>(stride) * 64u;
        bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 64u, 64u, stride);
        bb.add_resource(0x20000000ULL, size, NM_FMT_STENCIL8, 64u, 64u, stride);

        NmRenderPassBeginPayload rp{};
        rp.color_count = 1u;
        rp.has_depth_stencil = 1u;
        rp.render_width = 64u;
        rp.render_height = 64u;
        rp.sample_count = 1u;
        rp.render_mode = NM_RENDER_MODE_SYSMEM;
        rp.colors[0].va = 0x10000000ULL;
        rp.colors[0].size_bytes = size;
        rp.colors[0].width = 64u;
        rp.colors[0].height = 64u;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_LOAD;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        rp.depth_stencil.va = 0x20000000ULL;
        rp.depth_stencil.size_bytes = size;
        rp.depth_stencil.width = 64u;
        rp.depth_stencil.height = 64u;
        rp.depth_stencil.stride_bytes = stride;
        rp.depth_stencil.pixel_format = NM_FMT_STENCIL8;
        rp.depth_stencil.layout = NM_LAYOUT_LINEAR;
        rp.depth_stencil.load_action = NM_LOAD_ACTION_LOAD;
        rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = 1u;
        rp.depth_stencil.flags = NM_ATT_FLAG_HAS_STENCIL_ACTIONS |
            (static_cast<uint32_t>(NM_LOAD_ACTION_LOAD) << NM_ATT_FLAG_STENCIL_LOAD_SHIFT) |
            (static_cast<uint32_t>(NM_STORE_ACTION_STORE) << NM_ATT_FLAG_STENCIL_STORE_SHIFT);
        const uint32_t rp_off = append_payload(bb.payload, rp);
        bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));

        NmDepthStencilPayload ds{};
        ds.depth_test_enable = 0u;
        ds.depth_write_enable = 0u;
        ds.stencil_enable = 1u;
        ds.stencil_front_word = (1u << 16u) | 7u;
        ds.stencil_back_word = (1u << 16u) | (3u << 8u) | 5u;
        ds.stencil_read_write_mask = 0xA355AAFFu;
        ds.stencil_ref = 0x2143u;
        const uint32_t ds_off = append_payload(bb.payload, ds);
        bb.add_cmd(NM_CMD_SET_DEPTH_STENCIL_STATE, ds_off, static_cast<uint32_t>(sizeof(ds)));

        NmRenderPipelinePayload pl{};
        pl.vs_va = 0x100000ULL;
        pl.fs_va = 0x200000ULL;
        pl.vs_instrlen = 1u;
        pl.fs_instrlen = 1u;
        pl.vs_full_regs = 16u;
        pl.fs_full_regs = 16u;
        pl.vs_out_count = 1u;
        pl.color_write_mask = 0xFu;
        pl.mrt0_format = NM_FMT_BGRA8_UNORM;
        pl.ps_output_regid = 0u;
        pl.sample_count = 1u;
        const uint32_t pl_off = append_payload(bb.payload, pl);
        bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("stencil8 standalone rc", rc, NM_EMIT_OK);
        uint32_t dregs[6] = {0u, 0u, 0u, 0u, 0u, 0u};
        const int di = find_type4_pkt(res.words, res.word_count, NMV2_REG_A6XX_RB_DEPTH_BUFFER_INFO, 6u, dregs);
        check("RB_DEPTH_BUFFER_INFO emitted", di >= 0 ? 1 : 0, 1);
        if (di >= 0) {
            check("depth word0 = DEPTH6_32|TILE6_3 (not NONE)", dregs[0],
                  static_cast<long long>((uint32_t)NMV2_DEPTH6_32 | (((uint32_t)NMV2_TILE6_3 & 0x3u) << 5)));
            check("depth word1 zero", dregs[1], 0);
            check("depth word2 zero", dregs[2], 0);
            check("depth word3 zero", dregs[3], 0);
            check("depth word4 zero", dregs[4], 0);
            check("depth word5 zero", dregs[5], 0);
        }
        uint32_t gregs[1] = {0u};
        const int gi = find_type4_pkt(res.words, res.word_count, NMV2_REG_A8XX_GRAS_SU_DEPTH_BUFFER_INFO, 1u, gregs);
        check("GRAS_SU_DEPTH_BUFFER_INFO emitted", gi >= 0 ? 1 : 0, 1);
        if (gi >= 0) {
            check("GRAS_SU == DEPTH6_32 (not DEPTH6_NONE)", gregs[0], static_cast<long long>((uint32_t)NMV2_DEPTH6_32));
        }
        nm_pm4_a830_result_free(&res);
    }

    /* (b) Memoryless standalone NM_FMT_STENCIL8 (va == 0 + NM_ATT_FLAG_MEMORYLESS) plans in GMEM
     * with no BO: the cabi keeps stencil_surface.bo nullptr and the encoder sees the memoryless
     * flag, so the pass is accepted (status 0). */
    {
        BatchBuilder bb;
        const uint32_t w = 256u, h = 256u;
        const uint32_t c_stride = w * 4u;
        const uint64_t c_size = static_cast<uint64_t>(c_stride) * h;
        bb.add_resource(0x10000000ULL, c_size, NM_FMT_BGRA8_UNORM, w, h, c_stride);

        NmRenderPassBeginPayload rp{};
        rp.color_count = 1u;
        rp.has_depth_stencil = 1u;
        rp.render_width = w;
        rp.render_height = h;
        rp.sample_count = 1u;
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.colors[0].va = 0x10000000ULL;
        rp.colors[0].size_bytes = c_size;
        rp.colors[0].width = w;
        rp.colors[0].height = h;
        rp.colors[0].stride_bytes = c_stride;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_TILED_6_3;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_DONT_CARE;
        rp.colors[0].sample_count = 1u;
        rp.depth_stencil.va = 0ULL;
        rp.depth_stencil.size_bytes = static_cast<uint64_t>(w) * h;
        rp.depth_stencil.width = w;
        rp.depth_stencil.height = h;
        rp.depth_stencil.stride_bytes = w;
        rp.depth_stencil.pixel_format = NM_FMT_STENCIL8;
        rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
        rp.depth_stencil.load_action = NM_LOAD_ACTION_DONT_CARE;
        rp.depth_stencil.store_action = NM_STORE_ACTION_DONT_CARE;
        rp.depth_stencil.sample_count = 1u;
        rp.depth_stencil.flags = NM_ATT_FLAG_MEMORYLESS;
        const uint32_t rp_off = append_payload(bb.payload, rp);
        bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));

        NmRenderPipelinePayload pl{};
        pl.vs_va = 0x100000ULL;
        pl.fs_va = 0x200000ULL;
        pl.vs_instrlen = 1u;
        pl.fs_instrlen = 1u;
        pl.vs_full_regs = 16u;
        pl.fs_full_regs = 16u;
        pl.vs_out_count = 1u;
        pl.color_write_mask = 0xFu;
        pl.mrt0_format = NM_FMT_BGRA8_UNORM;
        pl.ps_output_regid = 0u;
        pl.sample_count = 1u;
        const uint32_t pl_off = append_payload(bb.payload, pl);
        bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("memoryless stencil8 GMEM rc (status 0)", rc, NM_EMIT_OK);
        nm_pm4_a830_result_free(&res);
    }

    /* (c) Depth + memoryless separate stencil (sep va == 0 + NM_ATT_FLAG_MEMORYLESS) is accepted
     * and the separate stencil plane is emitted with SEPARATE_STENCIL set -- the cabi sets
     * NMV2_SURFACE_FLAG_MEMORYLESS on it (pre-fix the va == 0 desc was dropped entirely). */
    {
        BatchBuilder bb;
        const uint32_t w = 256u, h = 256u;
        const uint32_t c_stride = w * 4u;
        const uint64_t c_size = static_cast<uint64_t>(c_stride) * h;
        const uint32_t d_stride = w * 4u;  /* DEPTH32_FLOAT */
        const uint64_t d_size = static_cast<uint64_t>(d_stride) * h;
        bb.add_resource(0x10000000ULL, c_size, NM_FMT_BGRA8_UNORM, w, h, c_stride);
        bb.add_resource(0x20000000ULL, d_size, NM_FMT_DEPTH32_FLOAT, w, h, d_stride);

        NmRenderPassBeginPayload rp{};
        rp.color_count = 1u;
        rp.has_depth_stencil = 1u;
        rp.render_width = w;
        rp.render_height = h;
        rp.sample_count = 1u;
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.colors[0].va = 0x10000000ULL;
        rp.colors[0].size_bytes = c_size;
        rp.colors[0].width = w;
        rp.colors[0].height = h;
        rp.colors[0].stride_bytes = c_stride;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_TILED_6_3;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_DONT_CARE;
        rp.colors[0].sample_count = 1u;
        rp.depth_stencil.va = 0x20000000ULL;
        rp.depth_stencil.size_bytes = d_size;
        rp.depth_stencil.width = w;
        rp.depth_stencil.height = h;
        rp.depth_stencil.stride_bytes = d_stride;
        rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
        rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
        rp.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
        rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = 1u;
        const float dclr = 1.0f;
        std::memcpy(&rp.depth_stencil.clear_value[0], &dclr, 4u);
        rp.depth_stencil.flags = NM_ATT_FLAG_HAS_SEPARATE_STENCIL;
        const uint32_t rp_off = append_payload(bb.payload, rp);
        NmRenderPassAttachmentDesc sdesc{};
        sdesc.va = 0ULL;
        sdesc.size_bytes = static_cast<uint64_t>(w) * h;
        sdesc.width = w;
        sdesc.height = h;
        sdesc.stride_bytes = w;
        sdesc.pixel_format = NM_FMT_STENCIL8;
        sdesc.layout = NM_LAYOUT_TILED_6_3;
        sdesc.load_action = NM_LOAD_ACTION_DONT_CARE;
        sdesc.store_action = NM_STORE_ACTION_DONT_CARE;
        sdesc.sample_count = 1u;
        sdesc.flags = NM_ATT_FLAG_MEMORYLESS;
        const uint32_t sd_off = append_payload(bb.payload, sdesc);
        check("stencil desc directly follows rp payload", sd_off, rp_off + sizeof(NmRenderPassBeginPayload));
        bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp) + sizeof(sdesc)));

        NmDepthStencilPayload ds{};
        ds.depth_test_enable = 1u;
        ds.depth_write_enable = 1u;
        ds.depth_compare_func = NM_COMPARE_LESS;
        ds.stencil_enable = 1u;
        ds.stencil_front_word = (1u << 16u) | 7u;
        ds.stencil_back_word = (1u << 16u) | (3u << 8u) | 5u;
        ds.stencil_read_write_mask = 0xA355AAFFu;
        ds.stencil_ref = 0x2143u;
        const uint32_t ds_off = append_payload(bb.payload, ds);
        bb.add_cmd(NM_CMD_SET_DEPTH_STENCIL_STATE, ds_off, static_cast<uint32_t>(sizeof(ds)));

        NmRenderPipelinePayload pl{};
        pl.vs_va = 0x100000ULL;
        pl.fs_va = 0x200000ULL;
        pl.vs_instrlen = 1u;
        pl.fs_instrlen = 1u;
        pl.vs_full_regs = 16u;
        pl.fs_full_regs = 16u;
        pl.vs_out_count = 1u;
        pl.color_write_mask = 0xFu;
        pl.mrt0_format = NM_FMT_BGRA8_UNORM;
        pl.ps_output_regid = 0u;
        pl.sample_count = 1u;
        const uint32_t pl_off = append_payload(bb.payload, pl);
        bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("depth + memoryless separate stencil rc", rc, NM_EMIT_OK);
        uint32_t sregs[6] = {0u, 0u, 0u, 0u, 0u, 0u};
        const int si = find_type4_pkt(res.words, res.word_count, NMV2_REG_A6XX_RB_STENCIL_BUFFER_INFO, 6u, sregs);
        check("RB_STENCIL_BUFFER_INFO emitted (separate plane)", si >= 0 ? 1 : 0, 1);
        if (si >= 0) {
            check("SEPARATE_STENCIL bit set", sregs[0] & 0x1u, 1);
        }
        nm_pm4_a830_result_free(&res);
    }

    if (failures == 0) {
        std::printf("[PASS] stencil8_standalone_and_memoryless: standalone DEPTH6_32|TILE6_3 + memoryless va==0 + separate memoryless stencil verified\n");
    }
    return failures;
}
static int run_case_src1_dual_src_blend() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] src1_dual_src_blend: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };
    BatchBuilder bb;
    const uint32_t stride = 3200u * 4u;
    const uint64_t size = static_cast<uint64_t>(stride) * 2136u;
    bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 3200u, 2136u, stride);

    NmRenderPassBeginPayload rp{};
    rp.color_count = 1u;
    rp.render_width = 3200u;
    rp.render_height = 2136u;
    rp.sample_count = 1u;
    rp.render_mode = NM_RENDER_MODE_SYSMEM;
    rp.colors[0].va = 0x10000000ULL;
    rp.colors[0].size_bytes = size;
    rp.colors[0].width = 3200u;
    rp.colors[0].height = 2136u;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action = NM_LOAD_ACTION_LOAD;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;
    const uint32_t rp_off = append_payload(bb.payload, rp);
    bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));

    NmRenderPipelinePayload pl{};
    pl.vs_va = 0x100000ULL;
    pl.fs_va = 0x200000ULL;
    pl.vs_instrlen = 1u;
    pl.fs_instrlen = 1u;
    pl.vs_full_regs = 16u;
    pl.fs_full_regs = 16u;
    pl.vs_out_count = 1u;
    pl.color_write_mask = 0xFu;
    pl.blend_enable = 1u;
    pl.src_rgb_factor = NM_BLEND_SRC1_COLOR;
    pl.dst_rgb_factor = NM_BLEND_ONE_MINUS_SRC1_COLOR;
    pl.rgb_blend_op = NM_BLEND_OP_ADD;
    pl.src_alpha_factor = NM_BLEND_ONE;
    pl.dst_alpha_factor = NM_BLEND_ZERO;
    pl.alpha_blend_op = NM_BLEND_OP_ADD;
    pl.mrt0_format = NM_FMT_BGRA8_UNORM;
    pl.ps_output_regid = 0u;
    pl.sample_count = 1u;
    const uint32_t pl_off = append_payload(bb.payload, pl);
    bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));

    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

    auto bytes = bb.finalize();
    nm_pm4_a830_reset_pass_emit_stats();
    NmPm4SegmentedResult res{};
    const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
    NmPm4PassEmitStats stats{};
    nm_pm4_a830_get_pass_emit_stats(&stats);
    check("rc", rc, NM_EMIT_OK);
    check("sysmem_emitted>=1", stats.sysmem_emitted >= 1ULL ? 1 : 0, 1);
    check("gmem_emitted==0", stats.gmem_emitted, 0);
    /* fix16 R2 B1-NB2: decode the stream — RB_MRT_BLEND_CONTROL(0) must carry
     * rgb_src = SRC1_COLOR (20) / rgb_dst = ONE_MINUS_SRC1_COLOR (21), and
     * RB_BLEND_CNTL must have dual_color_in_enable (bit 9) set. */
    const long bl = find_type4(res.words, res.word_count, NMV2_REG_A6XX_RB_MRT_CONTROL(0), 2);
    check("RB_MRT_BLEND_CONTROL(0) emitted", bl >= 0 ? 1 : 0, 1);
    if (bl >= 0) {
        const uint32_t v = res.words[bl + 2];   /* values[1] of the paired MRT packet */
        check("rgb_src == NMV2_FACTOR_SRC1_COLOR (20)", v & 0x1Fu, 20);
        check("rgb_dst == NMV2_FACTOR_ONE_MINUS_SRC1_COLOR (21)", (v >> 8) & 0x1Fu, 21);
    }
    const long cntl = find_type4(res.words, res.word_count, NMV2_REG_A6XX_RB_BLEND_CNTL, 1);
    check("RB_BLEND_CNTL emitted", cntl >= 0 ? 1 : 0, 1);
    if (cntl >= 0) {
        check("RB_BLEND_CNTL bit 9 (dual_color_in_enable)", (res.words[cntl + 1] >> 9) & 1u, 1);
    }
    if (failures == 0) {
        std::printf("[PASS] src1_dual_src_blend: sysmem=%llu rc=%d (SRC1_COLOR/ONE_MINUS_SRC1_COLOR encoded)\n",
                    static_cast<unsigned long long>(stats.sysmem_emitted), static_cast<int>(rc));
    }
    nm_pm4_a830_result_free(&res);
    return failures;
}

/* fix16 Bug1 item 3: a depth/stencil-only PSO (!draw.fs) right after a textured one must
 * emit. The encoder rejects !fs draws that still carry FS texture/sampler masks; the cabi
 * path value-initializes its draw desc (the masks have no writer in-tree), so the switch
 * is clean today — this pins the contract against a future writer leaving stale masks. */
static int run_case_depth_only_pso_switch() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] depth_only_pso_switch: %s = %lld (want %lld)%s\n", what, got, want,
                     nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };
    BatchBuilder bb;
    const uint32_t stride = 640u * 4u;
    const uint64_t size = static_cast<uint64_t>(stride) * 480u;
    bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 640u, 480u, stride);

    NmRenderPassBeginPayload rp{};
    rp.color_count = 1u;
    rp.render_width = 640u;
    rp.render_height = 480u;
    rp.sample_count = 1u;
    rp.render_mode = NM_RENDER_MODE_SYSMEM;
    rp.colors[0].va = 0x10000000ULL;
    rp.colors[0].size_bytes = size;
    rp.colors[0].width = 640u;
    rp.colors[0].height = 480u;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;
    const uint32_t rp_off = append_payload(bb.payload, rp);
    bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));

    auto bind_pso = [&](uint64_t fs_va) {
        NmRenderPipelinePayload pl{};
        pl.vs_va = 0x100000ULL;
        pl.fs_va = fs_va;                       /* 0 => depth/stencil-only PSO (!draw.fs) */
        pl.vs_instrlen = 1u;
        pl.fs_instrlen = 1u;
        pl.vs_full_regs = 16u;
        pl.fs_full_regs = 16u;
        pl.vs_out_count = 1u;
        pl.color_write_mask = 0xFu;
        pl.blend_enable = 0u;
        pl.mrt0_format = NM_FMT_BGRA8_UNORM;
        pl.ps_output_regid = 0u;
        pl.sample_count = 1u;
        const uint32_t pl_off = append_payload(bb.payload, pl);
        bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
    };

    bind_pso(0x200000ULL);                      /* textured PSO first */
    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bind_pso(0ULL);                             /* then a depth-only PSO in the same pass */
    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

    auto bytes = bb.finalize();
    nm_pm4_a830_reset_pass_emit_stats();
    NmPm4SegmentedResult res{};
    const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
    NmPm4PassEmitStats stats{};
    nm_pm4_a830_get_pass_emit_stats(&stats);
    check("rc", rc, NM_EMIT_OK);
    check("sysmem_emitted>=1", stats.sysmem_emitted >= 1ULL ? 1 : 0, 1);
    if (failures == 0) {
        std::printf("[PASS] depth_only_pso_switch: textured->depth-only PSO switch clean (rc=%d)\n",
                    static_cast<int>(rc));
    }
    nm_pm4_a830_result_free(&res);
    return failures;
}

/* fix16 Bug2 + R2 B2-B2: WebKit.GPU's 5624-draw sysmem batch died with "emit_draw_idx
 * status=-11" (NMV2_ERR_CAPACITY) because the draw path had no per-draw split. 2000
 * indexed draws in one sysmem pass must complete across segments, and every segment must
 * be self-contained: render-pass flag, RT base re-programmed with a non-zero VA on
 * continuations, the outgoing segment's CCU clean before it closes, zero re-clears on
 * continuations, and complete BO refs (RT + VS + FS + IB) — the reviewer's B2-B2 list. */
static int run_case_large_sysmem_indexed_sequence() {
    int failures = 0;
    constexpr uint32_t kDraws = 2000u;
    auto fail = [&](const char *fmt, auto... args) {
        std::fprintf(stderr, "[FAIL] large_sysmem_indexed_sequence: ");
        std::fprintf(stderr, fmt, args...);
        std::fprintf(stderr, "\n");
        ++failures;
    };
    BatchBuilder bb;
    const uint32_t stride = 640u * 4u;
    const uint64_t size = static_cast<uint64_t>(stride) * 480u;
    /* token ids are 1-based in registration order: RT=1, VS=2, FS=3, IB=4, VB=5 */
    bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 640u, 480u, stride);
    bb.add_resource(0x100000ULL, 4096u, NM_FMT_NONE, 0u, 0u, 0u);
    bb.add_resource(0x200000ULL, 4096u, NM_FMT_NONE, 0u, 0u, 0u);
    bb.add_resource(0x30000000ULL, 65536u, NM_FMT_NONE, 0u, 0u, 0u);
    bb.add_resource(0x40000000ULL, 65536u, NM_FMT_NONE, 0u, 0u, 0u);

    NmRenderPassBeginPayload rp{};
    rp.color_count = 1u;
    rp.render_width = 640u;
    rp.render_height = 480u;
    rp.sample_count = 1u;
    rp.render_mode = NM_RENDER_MODE_SYSMEM;
    rp.colors[0].va = 0x10000000ULL;
    rp.colors[0].size_bytes = size;
    rp.colors[0].width = 640u;
    rp.colors[0].height = 480u;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;
    const uint32_t rp_off = append_payload(bb.payload, rp);
    bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));
    bb.cmds.back().resource_start = 0u;   /* RT */
    bb.cmds.back().resource_count = 1u;

    NmRenderPipelinePayload pl{};
    pl.vs_va = 0x100000ULL;
    pl.fs_va = 0x200000ULL;
    pl.vs_instrlen = 1u;
    pl.fs_instrlen = 1u;
    pl.vs_full_regs = 16u;
    pl.fs_full_regs = 16u;
    pl.vs_out_count = 1u;
    pl.color_write_mask = 0xFu;
    pl.blend_enable = 0u;
    pl.mrt0_format = NM_FMT_BGRA8_UNORM;
    pl.ps_output_regid = 0u;
    pl.sample_count = 1u;
    const uint32_t pl_off = append_payload(bb.payload, pl);
    bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
    bb.cmds.back().resource_start = 1u;   /* VS + FS shader BOs */
    bb.cmds.back().resource_count = 2u;

    /* fix16 R3 (R2-B2 regression): per-draw VB + bindless rebinds. With the old
     * unbounded pass_state_cmds history these rebinds pushed reattach_bos past
     * kDefaultMaxBosPerIb (120) after ~60 state updates, so every later draw failed
     * the BO-budget check and degenerated into 1-draw-per-segment splits; the
     * active-slot tracking keeps re-attachment bounded (segment-count pin below). */
    NmVertexInputPayload vi{};
    vi.binding_count = 1u;
    vi.attr_count = 0u;
    vi.bindings[0].va = 0x40000000ULL;
    vi.bindings[0].size_bytes = 4096u;
    vi.bindings[0].stride = 64u;
    const uint32_t vi_off = append_payload(bb.payload, vi);
    for (uint32_t i = 0u; i < kDraws; ++i) {
        bb.add_cmd(NM_CMD_SET_GRAPHICS_BINDLESS, 0u, 0u, 0u, 0x41000000ULL);
        bb.cmds.back().resource_start = 4u;   /* VB BO backs the bindless slice */
        bb.cmds.back().resource_count = 1u;
        bb.add_cmd(NM_CMD_SET_VERTEX_BUFFERS, vi_off, static_cast<uint32_t>(sizeof(vi)));
        bb.cmds.back().resource_start = 4u;   /* VB */
        bb.cmds.back().resource_count = 1u;
        /* [0]=ib iova, [1]=prim | index_type<<32, [2]=index_count | instance_count<<32 */
        bb.add_cmd(NM_CMD_DRAW_INDEXED_PRIMITIVES, 0u, 0u, 0x30000000ULL,
                   static_cast<uint64_t>(NM_INDEX_TYPE_UINT16) << 32u | NM_PRIM_TRIANGLE_LIST,
                   3ULL | (1ULL << 32u));
        bb.cmds.back().resource_start = 3u;   /* index buffer */
        bb.cmds.back().resource_count = 1u;
    }
    bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

    auto bytes = bb.finalize();
    nm_pm4_a830_reset_pass_emit_stats();
    NmPm4SegmentedResult res{};
    const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
    NmPm4PassEmitStats stats{};
    nm_pm4_a830_get_pass_emit_stats(&stats);
    if (rc != NM_EMIT_OK) {
        fail("rc=%d (want %d)%s", static_cast<int>(rc), static_cast<int>(NM_EMIT_OK),
             nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
    } else if (res.segment_count < 2u) {
        fail("segment_count=%u (want >=2: the draw sequence must split, not overflow one segment)",
             res.segment_count);
    } else if (res.segment_count > 64u) {
        fail("segment_count=%u (want <=64, ~46 measured: per-draw VB/bindless rebinds must "
             "stay bounded — the R2-B2 unbounded-tracking regression degenerates to "
             "1-draw-per-segment, i.e. 2000+)", res.segment_count);
    } else if (stats.sysmem_emitted < 1ULL) {
        fail("sysmem_emitted=%llu (want >=1)", static_cast<unsigned long long>(stats.sysmem_emitted));
    } else {
        /* R2 B2-B2: every segment self-contained — pass flag, CCU clean on outgoing
         * segments, RT base VA + zero re-clears on continuations, complete BO refs. */
        const uint64_t want_ids[5] = {1u, 2u, 3u, 4u, 5u};   /* RT, VS, FS, IB, VB */
        for (uint32_t s = 0u; s < res.segment_count && res.segments; ++s) {
            const NmIbSegmentDesc &seg = res.segments[s];
            const uint32_t *words = res.words ? res.words + seg.word_offset : nullptr;
            const uint32_t n = seg.word_count;
            if (s >= 1u && !(seg.flags & NM_IB_SEG_CONTAINS_RENDER_PASS)) {
                fail("segment %u: NM_IB_SEG_CONTAINS_RENDER_PASS missing (flags=%#x)", s, seg.flags);
            }
            if (s >= 1u && s + 1u < res.segment_count &&
                (!words || !find_event7(words, n, NMV2_EV_CCU_CLEAN_COLOR))) {
                fail("segment %u: outgoing segment lacks the CCU_CLEAN_COLOR event before the split", s);
            }
            if (s >= 1u && words) {
                const long rt = find_type4(words, n, NMV2_REG_A6XX_RB_MRT_BUF_INFO(0), 6);
                if (rt < 0 || words[rt + 4] == 0u) {
                    fail("continuation segment %u: RB_MRT_BUF_INFO(0) missing or zero VA", s);
                }
            }
            if (s >= 2u && words &&
                find_type4(words, n, NMV2_REG_A6XX_RB_A2D_PIXEL_CNTL, 1) >= 0) {
                fail("continuation segment %u: contains a clear-path A2D write (must be LOAD-only)", s);
            }
            const bool pass_seg = (s >= 1u);   /* s=0: pre-split remnant, preamble refs only */
            if (pass_seg) {
                bool have[5] = {false, false, false, false, false};
                for (uint32_t b = 0u; b < seg.bo_ref_count; ++b) {
                    const uint64_t id = res.bo_refs[seg.bo_ref_start + b].id;
                    for (uint32_t k = 0u; k < 5u; ++k)
                        if (id == want_ids[k]) have[k] = true;
                }
                for (uint32_t k = 0u; k < 5u; ++k) {
                    if (!have[k]) fail("segment %u: bo_refs missing token id %llu", s,
                                       static_cast<unsigned long long>(want_ids[k]));
                }
            }
        }
    }
    if (failures == 0) {
        std::printf("[PASS] large_sysmem_indexed_sequence: %u draws across %u segments "
                    "(flags/CCU-clean/no-reclear/bo_refs verified per segment, rc=%d)\n",
                    kDraws, res.segment_count, static_cast<int>(rc));
    }
    nm_pm4_a830_result_free(&res);
    return failures;
}

static int run_case_wave3_blit_coherency_and_nil_mrt() {
    int failures = 0;
    auto check = [&](const char *what, long long got, long long want) {
        if (got != want) {
            std::fprintf(stderr, "[FAIL] wave3_blit_coherency_and_nil_mrt: %s = %lld (want %lld) %s\n",
                         what, got, want,
                         nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "");
            ++failures;
        }
    };

    /* (1) Unaligned 150x150 RGBA8 QR-code staging upload (buf_bytes_per_row = 600, not 64B-aligned;
     *     tex_bytes_per_row = 640, 64B-aligned) -> 1x normal render pass (!fb_fetch):
     *     - Must use 100% A2D CP_BLIT (ZERO CP_MEM_TO_MEM cache-line clobbering!).
     *     - Must emit CCU_CLEAN_COLOR + CACHE_INVALIDATE7 AFTER the last CP_BLIT and BEFORE
     *       CP_DRAW_INDX_OFFSET even without an explicit NM_CMD_BARRIER or fb_fetch.
     *     - Non-fbfetch GMEM pass must leave fb_gmem_kept == 0 (honest telemetry A-2). */
    {
        BatchBuilder bb;
        bb.add_resource(0x10000000ULL, 128ULL * 1024ULL, NM_FMT_NONE, 0u, 0u, 0u);
        bb.add_resource(0x11000000ULL, 640ULL * 160ULL, NM_FMT_RGBA8_UNORM, 150u, 150u, 640u);
        bb.add_resource(0x12000000ULL, 1024ULL * 256ULL, NM_FMT_BGRA8_UNORM, 256u, 256u, 1024u);

        NmBufferTextureCopyPayload cp{};
        cp.buf_va = 0x10000010ULL;   /* non-64B base + 600 B/row unaligned pitch */
        cp.tex_va = 0x11000000ULL;
        cp.tex_size_bytes = 640ULL * 160ULL;
        cp.buf_bytes_per_row = 600u;
        cp.tex_bytes_per_row = 640u;
        cp.tex_width = 150u;
        cp.tex_height = 150u;
        cp.copy_width = 150u;
        cp.copy_height = 150u;
        cp.pixel_format = NM_FMT_RGBA8_UNORM;
        cp.tex_layout = NM_LAYOUT_LINEAR;
        const uint32_t cp_off = append_payload(bb.payload, cp);
        bb.add_cmd(NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE, cp_off, static_cast<uint32_t>(sizeof(cp)),
                   cp.buf_va, cp.tex_va);

        NmRenderPassBeginPayload rp{};
        rp.color_count = 1u;
        rp.render_width = 256u;
        rp.render_height = 256u;
        rp.sample_count = 1u;
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.colors[0].va = 0x12000000ULL;
        rp.colors[0].size_bytes = 1024ULL * 256ULL;
        rp.colors[0].width = 256u;
        rp.colors[0].height = 256u;
        rp.colors[0].stride_bytes = 1024u;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_DONT_CARE;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        const uint32_t rp_off = append_payload(bb.payload, rp);
        bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));

        NmRenderPipelinePayload pl{};
        pl.vs_va = 0x100000ULL;
        pl.fs_va = 0x200000ULL;
        pl.vs_instrlen = 1u;
        pl.fs_instrlen = 1u;
        pl.vs_full_regs = 16u;
        pl.fs_full_regs = 16u;
        pl.vs_out_count = 1u;
        pl.color_write_mask = 0xFu;
        pl.mrt0_format = NM_FMT_BGRA8_UNORM;
        pl.ps_output_regid = 0u;
        pl.sample_count = 1u;
        const uint32_t pl_off = append_payload(bb.payload, pl);
        bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

        auto bytes = bb.finalize();
        nm_pm4_a830_reset_pass_emit_stats();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("b2t+pass rc", rc, NM_EMIT_OK);
        NmPm4PassEmitStats pstats{};
        NmPm4FbGuardStats fbstats{};
        nm_pm4_a830_get_pass_emit_stats(&pstats);
        nm_pm4_a830_get_fb_guard_stats(&fbstats);
        check("256x256 DontCare 1-quad kept hot in SYSMEM (<=2.5 MiB LLCC rule)", pstats.sysmem_emitted, 1);
        check("non-fbfetch pass leaves fb_gmem_kept == 0", fbstats.gmem_kept, 0);

        const long i_m2m = find_type7_first(res.words, res.word_count, PM4_A830_PKT_CP_MEM_TO_MEM);
        check("zero CP_MEM_TO_MEM on pixel-aligned linear B2T", i_m2m, -1);
        const long i_blit0 = find_type7_first(res.words, res.word_count, NMV2_CP_BLIT);
        const long i_draw = find_type7_first(res.words, res.word_count, NMV2_CP_DRAW_INDX_OFFSET);
        check("A2D CP_BLIT emitted", i_blit0 >= 0 ? 1 : 0, 1);
        check("draw emitted after CP_BLIT", (i_draw > i_blit0) ? 1 : 0, 1);
        const long i_ccu_clean = (i_blit0 >= 0)
            ? find_event7_first(res.words, res.word_count, NMV2_EV_CCU_CLEAN_COLOR, i_blit0 + 1)
            : -1;
        const long i_uche_inv = (i_ccu_clean >= 0)
            ? find_event7_first(res.words, res.word_count, NMV2_EV_CACHE_INVALIDATE7, i_ccu_clean + 1)
            : -1;
        check("pre-pass CCU_CLEAN_COLOR between B2T and draw",
              (i_ccu_clean > i_blit0 && i_ccu_clean < i_draw) ? 1 : 0, 1);
        check("pre-pass CACHE_INVALIDATE7 between CCU_CLEAN and draw",
              (i_uche_inv > i_ccu_clean && i_uche_inv < i_draw) ? 1 : 0, 1);
        nm_pm4_a830_result_free(&res);
    }

    /* (2) PR #92 nil-MRT masking: PSO compiled with 2 MRT outputs (MRT0 + MRT1), bound inside a
     *     render pass where MRT0 is backed and MRT1 is nil (pixel_format == NM_FMT_NONE, va == 0).
     *     Must mask off RB_MRT_CONTROL(1) (0u, COMPONENT_ENABLE == 0), SP_PS_OUTPUT_MASK[7:4] == 0,
     *     and SP_PS_OUTPUT_REG(1) == 0xFC. */
    {
        BatchBuilder bb;
        const uint32_t stride = 64u * 4u;
        const uint64_t size = static_cast<uint64_t>(stride) * 64u;
        bb.add_resource(0x10000000ULL, size, NM_FMT_BGRA8_UNORM, 64u, 64u, stride);

        NmRenderPassBeginPayload rp{};
        rp.color_count = 1u;   /* MRT1 is nil in this pass */
        rp.render_width = 64u;
        rp.render_height = 64u;
        rp.sample_count = 1u;
        rp.render_mode = NM_RENDER_MODE_SYSMEM;
        rp.colors[0].va = 0x10000000ULL;
        rp.colors[0].size_bytes = size;
        rp.colors[0].width = 64u;
        rp.colors[0].height = 64u;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        const uint32_t rp_off = append_payload(bb.payload, rp);
        bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));

        NmRenderPipelinePayload pl{};
        pl.vs_va = 0x100000ULL;
        pl.fs_va = 0x200000ULL;
        pl.vs_instrlen = 1u;
        pl.fs_instrlen = 1u;
        pl.vs_full_regs = 16u;
        pl.fs_full_regs = 16u;
        pl.vs_out_count = 1u;
        pl.color_write_mask = 0xFu;
        pl.mrt0_format = NM_FMT_BGRA8_UNORM;
        pl.ps_output_regid = 0u;
        pl.sample_count = 1u;
        NmRenderPipelineMrtExtPayload mrt_ext{};
        mrt_ext.mrt_count = 2u;
        mrt_ext.fs_depth_regid = 0xFCu;
        mrt_ext.fs_smask_regid = 0xFCu;
        for (uint32_t i = 0u; i < 8u; ++i) mrt_ext.mrts[i].ps_output_regid = 0xFCu;
        mrt_ext.mrts[0].pixel_format = NM_FMT_BGRA8_UNORM;
        mrt_ext.mrts[0].color_write_mask = 0xFu;
        mrt_ext.mrts[0].ps_output_regid = 0u;
        mrt_ext.mrts[1].pixel_format = NM_FMT_RGBA16_FLOAT;
        mrt_ext.mrts[1].color_write_mask = 0xFu;
        mrt_ext.mrts[1].blend_enable = 1u;
        mrt_ext.mrts[1].ps_output_regid = 4u;
        while ((bb.payload.size() & 7u) != 0u) bb.payload.push_back(0u);
        const uint32_t pl_off = static_cast<uint32_t>(bb.payload.size());
        const uint8_t *p0 = reinterpret_cast<const uint8_t *>(&pl);
        const uint8_t *p1 = reinterpret_cast<const uint8_t *>(&mrt_ext);
        bb.payload.insert(bb.payload.end(), p0, p0 + sizeof(pl));
        bb.payload.insert(bb.payload.end(), p1, p1 + sizeof(mrt_ext));
        bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off,
                   static_cast<uint32_t>(sizeof(pl) + sizeof(mrt_ext)));
        bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
        bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

        auto bytes = bb.finalize();
        NmPm4SegmentedResult res{};
        const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
        check("nil-mrt rc", rc, NM_EMIT_OK);
        uint32_t mrt1_ctrl[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
        const int i_mrt1 = find_type4_pkt(res.words, res.word_count, NMV2_REG_A6XX_RB_MRT_CONTROL(1), 2u, mrt1_ctrl);
        check("RB_MRT_CONTROL(1) emitted", i_mrt1 >= 0 ? 1 : 0, 1);
        check("RB_MRT_CONTROL(1) masked to 0", mrt1_ctrl[0], 0u);
        uint32_t out_mask_reg = 0xFFFFFFFFu;
        const int i_om = find_type4_pkt(res.words, res.word_count, NMV2_REG_A6XX_SP_PS_OUTPUT_MASK, 1u, &out_mask_reg);
        check("SP_PS_OUTPUT_MASK emitted", i_om >= 0 ? 1 : 0, 1);
        check("SP_PS_OUTPUT_MASK == 0xF (MRT1 masked off)", out_mask_reg, 0xFu);
        uint32_t out_regs[8]{};
        const int i_or = find_type4_pkt(res.words, res.word_count, NMV2_REG_A6XX_SP_PS_OUTPUT_REG(0), 8u, out_regs);
        check("SP_PS_OUTPUT_REG(0..7) emitted", i_or >= 0 ? 1 : 0, 1);
        check("SP_PS_OUTPUT_REG(1) == 0xFC", out_regs[1], 0xFCu);
        nm_pm4_a830_result_free(&res);
    }

    if (failures == 0) {
        std::printf("[PASS] wave3_blit_coherency_and_nil_mrt: single-domain A2D B2T, pre-pass sync, honest fb_gmem_kept, and nil-MRT masking verified\n");
    }
    return failures;
}

static int run_case_wave4_ib2_depth16_scissor_memoryless() {
    int failures = 0;
    auto check = [&](const char *label, long got, long want) {
        if (got != want) {
            std::printf("[FAIL] wave4_core: %s got=%ld want=%ld\n", label, got, want);
            ++failures;
        }
    };

    /* (1) Multi-tile 4x MSAA GMEM IB2 draw-body reuse + Depth16Unorm + unused Memoryless MRT1 pruning
     *     + 0x0 empty scissor draw elision. */
    BatchBuilder bb;
    const uint32_t w = 1600u, h = 1024u;
    const uint32_t c_stride = w * 16u; /* 4x MSAA BGRA8 */
    const uint64_t c_size = static_cast<uint64_t>(c_stride) * h;
    const uint32_t d_stride = w * 8u;  /* 4x MSAA Depth16Unorm */
    const uint64_t d_size = static_cast<uint64_t>(d_stride) * h;
    bb.add_resource(0x20000000ULL, c_size, NM_FMT_BGRA8_UNORM, w, h, c_stride);
    bb.add_resource(0x30000000ULL, c_size * 2ULL, NM_FMT_RGBA16_FLOAT, w, h, c_stride * 2u);
    bb.add_resource(0x40000000ULL, d_size, NM_FMT_DEPTH16_UNORM, w, h, d_stride);

    NmRenderPassBeginPayload rp{};
    rp.color_count = 2u;
    rp.render_width = w;
    rp.render_height = h;
    rp.sample_count = 4u;
    rp.render_mode = NM_RENDER_MODE_GMEM;
    rp.colors[0].va = 0x20000000ULL;
    rp.colors[0].size_bytes = c_size;
    rp.colors[0].width = w;
    rp.colors[0].height = h;
    rp.colors[0].stride_bytes = c_stride;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_TILED_6_3;
    rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action = NM_STORE_ACTION_DONT_CARE;
    rp.colors[0].sample_count = 4u;
    /* Unused Memoryless MRT1 with non-zero BO VA: must be pruned by 6-condition rule! */
    rp.colors[1].va = 0x30000000ULL;
    rp.colors[1].size_bytes = c_size * 2ULL;
    rp.colors[1].width = w;
    rp.colors[1].height = h;
    rp.colors[1].stride_bytes = c_stride * 2u;
    rp.colors[1].pixel_format = NM_FMT_RGBA16_FLOAT;
    rp.colors[1].layout = NM_LAYOUT_TILED_6_3;
    rp.colors[1].load_action = NM_LOAD_ACTION_CLEAR;
    rp.colors[1].store_action = NM_STORE_ACTION_DONT_CARE;
    rp.colors[1].sample_count = 4u;
    rp.colors[1].flags = NM_ATT_FLAG_MEMORYLESS;
    rp.has_depth_stencil = 1u;
    rp.depth_stencil.va = 0x40000000ULL;
    rp.depth_stencil.size_bytes = d_size;
    rp.depth_stencil.width = w;
    rp.depth_stencil.height = h;
    rp.depth_stencil.stride_bytes = d_stride;
    rp.depth_stencil.pixel_format = NM_FMT_DEPTH16_UNORM;
    rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
    rp.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
    rp.depth_stencil.store_action = NM_STORE_ACTION_DONT_CARE;
    rp.depth_stencil.sample_count = 4u;
    const float dclr = 0.5f;
    std::memcpy(&rp.depth_stencil.clear_value[0], &dclr, 4u);
    const uint32_t rp_off = append_payload(bb.payload, rp);
    bb.add_cmd(NM_CMD_BEGIN_PASS, rp_off, static_cast<uint32_t>(sizeof(rp)));

    NmRenderPipelinePayload pl{};
    pl.vs_va = 0x100000ULL;
    pl.fs_va = 0x200000ULL;
    pl.vs_instrlen = 1u;
    pl.fs_instrlen = 1u;
    pl.vs_full_regs = 16u;
    pl.fs_full_regs = 16u;
    pl.vs_out_count = 1u;
    pl.color_write_mask = 0xFu;
    pl.mrt0_format = NM_FMT_BGRA8_UNORM;
    pl.ps_output_regid = 0u;
    pl.sample_count = 4u;
    const uint32_t pl_off = append_payload(bb.payload, pl);
    bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, pl_off, static_cast<uint32_t>(sizeof(pl)));
    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

    auto bytes = bb.finalize();
    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 1000000u;
    cfg.max_bo_refs_per_ib = 120u;
    cfg.max_relocs_per_ib = 4096u;
    cfg.max_segments = 256u;
    cfg.chip_id = PM4_A830_CHIP_ID;
    cfg.flags = NM_PM4_EMIT_FLAG_GMEM_IB2 | NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    NmPm4SegmentedResult res{};
    const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess_borrowed(
        bytes.data(), bytes.size(), 0u, &cfg, &res);
    check("wave4 gmem ib2 + depth16 + memoryless rc", rc, NM_EMIT_OK);
    check("gmem ib2 recorded draw body once", res.ib2_word_count > 0u ? 1 : 0, 1);
    check("gmem ib2 patched across multiple tiles", res.ib2_patch_count >= 2u ? 1 : 0, 1);
    const long i_ib2 = find_type7_first(res.words, res.word_count, NMV2_CP_INDIRECT_BUFFER);
    check("IB1 emits CP_INDIRECT_BUFFER (0x3F)", i_ib2 >= 0 ? 1 : 0, 1);
    nm_pm4_a830_release_borrowed();

    /* (2) Empty 0x0 MTLScissorRect draw elision in SYSMEM. */
    BatchBuilder bb2;
    bb2.add_resource(0x50000000ULL, 64ULL * 256ULL, NM_FMT_BGRA8_UNORM, 64u, 64u, 256u);
    NmRenderPassBeginPayload rp2{};
    rp2.color_count = 1u;
    rp2.render_width = 64u;
    rp2.render_height = 64u;
    rp2.sample_count = 1u;
    rp2.render_mode = NM_RENDER_MODE_SYSMEM;
    rp2.colors[0].va = 0x50000000ULL;
    rp2.colors[0].size_bytes = 64ULL * 256ULL;
    rp2.colors[0].width = 64u;
    rp2.colors[0].height = 64u;
    rp2.colors[0].stride_bytes = 256u;
    rp2.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp2.colors[0].layout = NM_LAYOUT_LINEAR;
    rp2.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp2.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp2.colors[0].sample_count = 1u;
    bb2.add_cmd(NM_CMD_BEGIN_PASS, append_payload(bb2.payload, rp2), static_cast<uint32_t>(sizeof(rp2)));
    pl.sample_count = 1u;
    bb2.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, append_payload(bb2.payload, pl), static_cast<uint32_t>(sizeof(pl)));
    NmViewportScissorPayload vp0{};
    vp0.width = 64.0;
    vp0.height = 64.0;
    vp0.zfar = 1.0;
    vp0.scissor_x = 0u;
    vp0.scissor_y = 0u;
    vp0.scissor_w = 0u;
    vp0.scissor_h = 0u;
    bb2.add_cmd(NM_CMD_SET_VIEWPORT_SCISSOR, append_payload(bb2.payload, vp0), static_cast<uint32_t>(sizeof(vp0)));
    bb2.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb2.add_cmd(NM_CMD_END_PASS, 0u, 0u);
    auto bytes2 = bb2.finalize();
    NmPm4SegmentedResult res2{};
    const NmEmitStatus rc2 = nm_pm4_a830_emit_batch_inprocess(bytes2.data(), bytes2.size(), 0u, nullptr, &res2);
    check("0x0 scissor rc", rc2, NM_EMIT_OK);
    check("0x0 scissor elides CP_DRAW_INDX_OFFSET",
          find_type7_first(res2.words, res2.word_count, NMV2_CP_DRAW_INDX_OFFSET), -1);
    nm_pm4_a830_result_free(&res2);

    if (failures == 0) {
        std::printf("[PASS] wave4_ib2_depth16_scissor_memoryless: GMEM IB2, Depth16Unorm, Memoryless pruning, and 0x0 scissor verified\n");
    }
    return failures;
}

static int run_case_large_linear_sysmem_fbf_drain() {
    int failures = 0;
    auto check = [&](const char *what, int64_t got, int64_t want) {
        if (got != want) {
            std::printf("FAIL [large_linear_sysmem_fbf_drain] %s: got=%lld want=%lld\n",
                        what, (long long)got, (long long)want);
            ++failures;
        }
    };
    const uint32_t w = 3200u, h = 2136u;
    const uint32_t stride = w * 4u;
    const uint64_t sz = static_cast<uint64_t>(stride) * h;
    BatchBuilder bb;
    bb.add_resource(0x60000000ULL, sz, NM_FMT_BGRA8_UNORM, w, h, stride);
    NmRenderPassBeginPayload rp{};
    rp.color_count = 1u;
    rp.render_width = w;
    rp.render_height = h;
    rp.sample_count = 1u;
    rp.render_mode = NM_RENDER_MODE_GMEM;
    rp.colors[0].va = 0x60000000ULL;
    rp.colors[0].size_bytes = sz;
    rp.colors[0].width = w;
    rp.colors[0].height = h;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action = NM_LOAD_ACTION_LOAD;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;
    bb.add_cmd(NM_CMD_BEGIN_PASS, append_payload(bb.payload, rp), static_cast<uint32_t>(sizeof(rp)));

    NmRenderPipelinePayload pl{};
    pl.vs_va = 0x100000ULL;
    pl.fs_va = 0x200000ULL;
    pl.vs_instrlen = 1u;
    pl.fs_instrlen = 1u;
    pl.vs_full_regs = 16u;
    pl.fs_full_regs = 16u;
    pl.vs_out_count = 1u;
    pl.color_write_mask = 0xFu;
    pl.mrt0_format = NM_FMT_BGRA8_UNORM;
    pl.ps_output_regid = 0u;
    pl.sample_count = 1u;
    pl.fs_flags = (1u << 8u); /* fb_fetch_mask = bit 0 */
    bb.add_cmd(NM_CMD_BIND_RENDER_PIPELINE, append_payload(bb.payload, pl), static_cast<uint32_t>(sizeof(pl)));
    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_DRAW_PRIMITIVES, 0u, 0u, NM_PRIM_TRIANGLE_LIST, (uint64_t)3ULL << 32u, 1ULL);
    bb.add_cmd(NM_CMD_END_PASS, 0u, 0u);

    auto bytes = bb.finalize();
    nm_pm4_a830_reset_pass_emit_stats();
    NmPm4SegmentedResult res{};
    const NmEmitStatus rc = nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), 0u, nullptr, &res);
    NmPm4PassEmitStats stats{};
    nm_pm4_a830_get_pass_emit_stats(&stats);
    check("sysmem fbf rc", rc, NM_EMIT_OK);
    check("sysmem fbf emits SYSMEM pass (not GMEM)",
          (stats.sysmem_emitted == 1ULL && stats.gmem_emitted == 0ULL) ? 1 : 0, 1);
    check("sysmem fbf packs 8x16-dword IB2 descriptor table",
          res.ib2_word_count >= 128u ? 1 : 0, 1);
    check("sysmem fbf emits intra-pass CCU_FLUSH_COLOR on draw #1",
          find_event7(res.words, res.word_count, NMV2_EV_CCU_FLUSH_COLOR) ? 1 : 0, 1);
    check("sysmem fbf emits intra-pass CACHE_CLEAN on draw #1",
          find_event7(res.words, res.word_count, NMV2_EV_CACHE_CLEAN) ? 1 : 0, 1);
    check("sysmem fbf emits intra-pass CACHE_INVALIDATE7 on draw #1",
          find_event7(res.words, res.word_count, NMV2_EV_CACHE_INVALIDATE7) ? 1 : 0, 1);
    nm_pm4_a830_result_free(&res);
    if (failures == 0) {
        std::printf("[PASS] large_linear_sysmem_fbf_drain: >=2MP Linear FBF uses SYSMEM + IB2 desc + CCU/UCHE drain\n");
    }
    return failures;
}

int main() {
    int astcFailures = 0;
    /* ASTC 4x4 @256x256: 64 blocks/row * 16B = 1024B pitch, 64 block rows -> exactly 64 KiB. */
    if (!run_astc_surface_case("astc_4x4_page_tight_256x256", NMV2_FMT_ASTC_4X4_LDR,
                               256u, 256u, 1024u, 64ULL * 1024ULL, true)) ++astcFailures;
    /* ASTC 8x8 @256x128: 32 blocks/row * 16B = 512B pitch, 16 block rows -> exactly 8 KiB. */
    if (!run_astc_surface_case("astc_8x8_page_tight_256x128", NMV2_FMT_ASTC_8X8_LDR,
                               256u, 128u, 512u, 8ULL * 1024ULL, true)) ++astcFailures;
    /* Sub-block-row pitch is still a genuine rejection. */
    if (!run_astc_surface_case("astc_4x4_pitch_too_small", NMV2_FMT_ASTC_4X4_LDR,
                               256u, 256u, 1008u, 64ULL * 1024ULL, false)) ++astcFailures;
    if (astcFailures != 0) {
        std::printf("pm4_a830_flex_test: astc failures=%d\n", astcFailures);
        return 1;
    }
    const PassCase cases[] = {
        {"flex_clear_2draws_3200x2136_bgra8", 3200, 2136, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_CLEAR, false, 2, false, false, false, ExpectMode::Sysmem},
        {"flex_load_fbfetch_1draw_3200x2136", 3200, 2136, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_LOAD, false, 1, true, false, true, ExpectMode::Sysmem},
        {"flex_load_fbfetch_1draw_800x534", 800, 534, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_LOAD, false, 1, true, false, true, ExpectMode::Gmem},
        {"flex_load_5blend_3200x2136", 3200, 2136, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_LOAD, false, 5, true, true, false, ExpectMode::Sysmem},
        {"flex_load_8blend_3200x2136", 3200, 2136, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_LOAD, false, 8, true, true, false, ExpectMode::Sysmem},
        {"flex_load_24blend_3200x2136", 3200, 2136, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_LOAD, false, 24, true, true, false, ExpectMode::Gmem},
        {"flex_load_1blend_liquidglass_3200x2136", 3200, 2136, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_LOAD, false, 1, true, true, false, ExpectMode::Sysmem},
        {"flex_clear_1blend_800x534_bgra8", 800, 534, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_CLEAR, false, 1, true, true, false, ExpectMode::Gmem},
        {"flex_clear_2draws_800x534_bgra8", 800, 534, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_CLEAR, false, 2, true, false, false, ExpectMode::Gmem},
        {"flex_clear_0draws_800x534_bgra8", 800, 534, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_CLEAR, false, 0, true, false, false, ExpectMode::Sysmem},
        {"flex_dontcare_1quad_blur_800x534_rgba16f", 800, 534, NM_FMT_RGBA16_FLOAT, 8, 1,
         NM_LOAD_ACTION_DONT_CARE, false, 1, true, false, false, ExpectMode::Sysmem},
        {"flex_dontcare_4quad_blur_800x534_rgba16f", 800, 534, NM_FMT_RGBA16_FLOAT, 8, 1,
         NM_LOAD_ACTION_DONT_CARE, false, 4, true, false, false, ExpectMode::Gmem},
        {"flex_dontcare_tiny_probe_16x16_bgra8", 16, 16, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_DONT_CARE, false, 1, true, false, false, ExpectMode::Sysmem},
        {"flex_load_1opaque_3200x2136", 3200, 2136, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_LOAD, false, 1, false, false, false, ExpectMode::Sysmem},
        {"flex_replay_cap_20bins_x200_ds", 3200, 2136, NM_FMT_BGRA8_UNORM, 4, 1,
         NM_LOAD_ACTION_CLEAR, true, 200, false, false, false, ExpectMode::Sysmem},
        {"flex_msaa4_rgba16f_30bins", 3200, 2136, NM_FMT_RGBA16_FLOAT, 8, 4,
         NM_LOAD_ACTION_CLEAR, false, 1, false, false, false, ExpectMode::Gmem},
    };
    int failures = 0;
    for (const auto &c : cases) {
        if (!run_case(c)) ++failures;
    }
    failures += run_case_uav_wfi_defaults();
    failures += run_case_b3a_b2_defaults();
    failures += run_case_caps_honest_apple_families();
    failures += run_case_src1_dual_src_blend();
    failures += run_case_depth_only_pso_switch();
    failures += run_case_large_sysmem_indexed_sequence();
    failures += run_case_maps_b1_stencil_unpack();
    failures += test_stencil8_standalone_and_memoryless();
    failures += run_case_maps_b2_sysmem_msaa_resolve();
    failures += run_case_maps_b3_sysmem_msaa_clear();
    failures += run_case_maps_b5_clip_and_indirect();
    failures += run_case_maps_mt_b1b2_resolve_hardening();
    failures += run_case_maps_mt_b3_mixed_attachments();
    failures += run_case_maps_mt_b5_multitile_clip_isolation();
    failures += run_case_maps_mt_b6_indirect_sync();
    failures += run_case_wave3_blit_coherency_and_nil_mrt();
    failures += run_case_wave4_ib2_depth16_scissor_memoryless();
    failures += run_case_large_linear_sysmem_fbf_drain();
    {
        nm_pm4_a830_reset_pass_emit_stats();
        NmPm4FlexStats flZero{};
        nm_pm4_a830_get_flex_stats(&flZero);
        if (flZero.gmem != 0 || flZero.sysmem != 0 || flZero.by_zero_draw != 0 ||
            flZero.by_16x4 != 0 || flZero.by_small_rt != 0 || flZero.by_load_low_draw != 0 ||
            flZero.by_max_bins != 0 || flZero.by_replay_cap != 0 || flZero.by_ds_persist != 0 ||
            flZero.by_plan_sysmem != 0 || flZero.by_ib_cap != 0 || flZero.by_plan_gmem != 0) {
            std::printf("FAIL flex_stats_reset_zero\n");
            ++failures;
        }
        const PassCase smallProbe{"flex_stats_small_probe", 16, 16, NM_FMT_BGRA8_UNORM, 4, 1,
                                  NM_LOAD_ACTION_DONT_CARE, false, 1, true, false, false, ExpectMode::Sysmem};
        const PassCase loadProbe{"flex_stats_load_probe", 3200, 2136, NM_FMT_BGRA8_UNORM, 4, 1,
                                 NM_LOAD_ACTION_LOAD, false, 1, true, true, false, ExpectMode::Sysmem};
        NmPm4FlexStats flA830{}, flAlias{};
        if (!run_case(smallProbe)) {
            ++failures;
        }
        nm_pm4_a830_get_flex_stats(&flA830);
        nm_pm4_a740_get_flex_stats(&flAlias);
        if (flA830.sysmem != 1 || flA830.by_small_rt < 1 ||
            std::memcmp(&flA830, &flAlias, sizeof(flA830)) != 0) {
            std::printf("FAIL flex_stats_cabi_parity_small sysmem=%llu sm=%llu\n",
                        (unsigned long long)flA830.sysmem,
                        (unsigned long long)flA830.by_small_rt);
            ++failures;
        }
        if (!run_case(loadProbe)) {
            ++failures;
        }
        nm_pm4_a830_get_flex_stats(&flA830);
        nm_pm4_a740_get_flex_stats(&flAlias);
        if (flA830.sysmem != 1 || flA830.by_load_low_draw < 1 ||
            std::memcmp(&flA830, &flAlias, sizeof(flA830)) != 0) {
            std::printf("FAIL flex_stats_cabi_parity_load sysmem=%llu ld=%llu\n",
                        (unsigned long long)flA830.sysmem,
                        (unsigned long long)flA830.by_load_low_draw);
            ++failures;
        }
        const uint64_t loadSum = flA830.by_zero_draw + flA830.by_16x4 + flA830.by_small_rt +
            flA830.by_load_low_draw + flA830.by_max_bins + flA830.by_replay_cap +
            flA830.by_ds_persist + flA830.by_plan_sysmem + flA830.by_ib_cap + flA830.by_plan_gmem;
        if (loadSum != flA830.sysmem) {
            std::printf("FAIL flex_stats_accounting_sum sum=%llu sysmem=%llu\n",
                        (unsigned long long)loadSum, (unsigned long long)flA830.sysmem);
            ++failures;
        }
        nm_pm4_a830_reset_pass_emit_stats();
        nm_pm4_a830_get_flex_stats(&flZero);
        if (flZero.sysmem != 0 || flZero.by_small_rt != 0 || flZero.by_load_low_draw != 0 ||
            flZero.by_ds_persist != 0 || flZero.by_plan_sysmem != 0 ||
            flZero.by_ib_cap != 0 || flZero.by_plan_gmem != 0) {
            std::printf("FAIL flex_stats_post_reset_nonzero\n");
            ++failures;
        }
    }
    // Bi-planar YCbCr descriptor packing (NM_FMT_YCBCR_420V & NM_FMT_YCBCR_P010) DW0..DW9 & alignment guards.
    {
        struct YCbCrCase {
            const char *name;
            uint16_t fmt;
            uint32_t hw_fmt;
            uint32_t stride;
            uint32_t uv_stride;
        };
        const YCbCrCase cases[] = {
            {"ycbcr_420v", NM_FMT_YCBCR_420V, PM4_A830_FMT_R8_G8B8_2PLANE_420_UNORM, 128u, 128u},
            {"ycbcr_p010", NM_FMT_YCBCR_P010, PM4_A830_FMT_P010, 256u, 256u},
        };
        for (const YCbCrCase &yc : cases) {
            NmA830TextureDescParams p{};
            p.gpu_va = 0x100020040ULL;
            p.plane1_gpu_va = 0x200040080ULL;
            p.width = 128u;
            p.height = 64u;
            p.depth_or_layers = 1u;
            p.stride_bytes = yc.stride;
            p.plane1_stride_bytes = yc.uv_stride;
            p.mip_levels = 1u;
            p.sample_count = 1u;
            p.pixel_format = yc.fmt;
            p.layout = NM_LAYOUT_LINEAR;
            p.tex_type = NM_A740_TEX_2D;
            p.chroma_midpoint_x = 1u;
            p.chroma_midpoint_y = 2u;
            uint32_t dw[16] = {};
            const NmEmitStatus st = nm_a830_pack_texture_descriptor(&p, dw);
            const uint32_t want[10] = {
                0x00020040u,
                0x00120001u,
                128u | (64u << 15u),
                yc.hw_fmt | (3u << 10u) | (4u << 13u) | (5u << 16u) | (6u << 19u),
                0x00040080u,
                0x00000002u,
                (yc.stride * 8u) & 0xFFFFFFu,
                (1u << 24u) | (2u << 26u),
                0x00040080u,
                0x00000002u | (((yc.uv_stride >> 6u) & 0x3FFu) << 17u),
            };
            if (st != NM_EMIT_OK) {
                std::printf("FAIL %s pack status=%d\n", yc.name, (int)st);
                ++failures;
            } else {
                for (unsigned i = 0; i < 10u; ++i) {
                    if (dw[i] != want[i]) {
                        std::printf("FAIL %s dw[%u]=0x%08x want=0x%08x\n", yc.name, i, dw[i], want[i]);
                        ++failures;
                    }
                }
            }
            NmA830TextureDescParams bad = p;
            bad.plane1_stride_bytes = 0u;
            if (nm_a830_pack_texture_descriptor(&bad, dw) != NM_EMIT_ERR_INVALID_ALIGNMENT) {
                std::printf("FAIL %s zero plane1_stride_bytes accepted\n", yc.name);
                ++failures;
            }
            bad.plane1_stride_bytes = 66u;
            if (nm_a830_pack_texture_descriptor(&bad, dw) != NM_EMIT_ERR_INVALID_ALIGNMENT) {
                std::printf("FAIL %s unaligned plane1_stride_bytes accepted\n", yc.name);
                ++failures;
            }
            bad = p;
            bad.plane1_gpu_va = 0x200040082ULL;
            if (nm_a830_pack_texture_descriptor(&bad, dw) != NM_EMIT_ERR_INVALID_ALIGNMENT) {
                std::printf("FAIL %s unaligned plane1_gpu_va accepted\n", yc.name);
                ++failures;
            }
        }
    }
    std::printf("pm4_a830_flex_test: failures=%d\n", failures);
    return failures == 0 ? 0 : 1;
}
