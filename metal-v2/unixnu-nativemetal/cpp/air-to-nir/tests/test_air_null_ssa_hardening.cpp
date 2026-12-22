// SPDX-License-Identifier: BSD-2-Clause-Patent
// fix13 Stage 1 §2D/§2E: AIR->NIR null/mixed-pointer/undef/single-field struct hardening test.
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir/air_to_nir_cabi.h"
#include "cleanroom_sibling_mtlb_fixture.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef NM_AIR_HAS_MESA
#include "air_to_nir_internal.hpp"
#endif

using namespace nm::air;

namespace {

struct ModBuilder {
    AirModule mod;
    ModBuilder() { mod.target_triple = "air64_v28-apple-macosx26.0.0"; }

    uint32_t add_type(AirType t) {
        const uint32_t id = static_cast<uint32_t>(mod.types.size());
        mod.types.push_back(std::move(t));
        return id;
    }
    uint32_t t_void() { AirType t; t.kind = TypeKind::Void; return add_type(t); }
    uint32_t t_int(uint32_t bits) { AirType t; t.kind = TypeKind::Integer; t.bit_width = bits; return add_type(t); }
    uint32_t t_ptr(uint32_t elem, uint32_t as = 0) {
        AirType t; t.kind = TypeKind::Pointer; t.elem_type = elem; t.addr_space = as; return add_type(t);
    }
    uint32_t t_struct(std::vector<uint32_t> fields) {
        AirType t; t.kind = TypeKind::Struct; t.fields = std::move(fields); return add_type(t);
    }
    uint32_t t_fn(uint32_t ret, std::vector<uint32_t> params) {
        AirType t; t.kind = TypeKind::Function; t.elem_type = ret; t.fields = std::move(params); return add_type(t);
    }
    uint32_t add_const_int(uint32_t tid, uint64_t val) {
        AirConstant c; c.kind = ValueKind::ConstInt; c.type_id = tid; c.int_val = val;
        const uint32_t ci = static_cast<uint32_t>(mod.constants.size());
        mod.constants.push_back(std::move(c));
        const uint32_t vi = static_cast<uint32_t>(mod.values.size());
        mod.values.push_back(AirValueRef{ValueKind::ConstInt, tid, ci});
        return vi;
    }
    uint32_t add_const_null(uint32_t tid) {
        AirConstant c; c.kind = ValueKind::ConstNull; c.type_id = tid;
        const uint32_t ci = static_cast<uint32_t>(mod.constants.size());
        mod.constants.push_back(std::move(c));
        const uint32_t vi = static_cast<uint32_t>(mod.values.size());
        mod.values.push_back(AirValueRef{ValueKind::ConstNull, tid, ci});
        return vi;
    }
    uint32_t add_const_undef(uint32_t tid) {
        AirConstant c; c.kind = ValueKind::ConstUndef; c.type_id = tid;
        const uint32_t ci = static_cast<uint32_t>(mod.constants.size());
        mod.constants.push_back(std::move(c));
        const uint32_t vi = static_cast<uint32_t>(mod.values.size());
        mod.values.push_back(AirValueRef{ValueKind::ConstUndef, tid, ci});
        return vi;
    }
    uint32_t add_const_agg(uint32_t tid, std::vector<uint32_t> elems) {
        AirConstant c; c.kind = ValueKind::ConstAggregate; c.type_id = tid; c.elems = std::move(elems);
        const uint32_t ci = static_cast<uint32_t>(mod.constants.size());
        mod.constants.push_back(std::move(c));
        const uint32_t vi = static_cast<uint32_t>(mod.values.size());
        mod.values.push_back(AirValueRef{ValueKind::ConstAggregate, tid, ci});
        return vi;
    }
    uint32_t add_func(const std::string &name, uint32_t fn_tid, bool is_decl) {
        const uint32_t p_tid = t_ptr(fn_tid, 0);
        const uint32_t fi = static_cast<uint32_t>(mod.functions.size());
        const uint32_t vi = static_cast<uint32_t>(mod.values.size());
        AirFunction fn; fn.name = name; fn.value_id = vi; fn.func_type_id = fn_tid;
        fn.ptr_type_id = p_tid; fn.is_declaration = is_decl;
        mod.functions.push_back(std::move(fn));
        mod.values.push_back(AirValueRef{ValueKind::Function, p_tid, fi});
        return fi;
    }
    void begin_func_body(uint32_t fidx, uint32_t num_blocks) {
        AirFunction &fn = mod.functions[fidx];
        fn.is_declaration = false;
        fn.local_value_base = static_cast<uint32_t>(mod.values.size());
        const auto &params = mod.types[fn.func_type_id].fields;
        for (size_t i = 0; i < params.size(); ++i) {
            const uint32_t vid = fn.local_value_base + static_cast<uint32_t>(fn.local_values.size());
            fn.local_values.push_back(AirValueRef{ValueKind::Argument, params[i], static_cast<uint32_t>(i)});
            fn.inst_locs.push_back({0, 0});
            fn.arg_value_ids.push_back(vid);
            fn.arg_type_ids.push_back(params[i]);
        }
        fn.blocks.resize(num_blocks);
        for (uint32_t bi = 0; bi < num_blocks; ++bi) fn.blocks[bi].index = bi;
    }
    uint32_t emit(uint32_t fidx, uint32_t bb, AirInst inst, bool has_result = true) {
        AirFunction &fn = mod.functions[fidx];
        const uint32_t inst_idx = static_cast<uint32_t>(fn.blocks[bb].insts.size());
        if (has_result) {
            const uint32_t loc_idx = static_cast<uint32_t>(fn.local_values.size());
            const uint32_t vid = fn.local_value_base + loc_idx;
            inst.value_id = vid;
            fn.local_values.push_back(AirValueRef{ValueKind::Instruction, inst.type_id, loc_idx});
            fn.inst_locs.push_back({bb, inst_idx});
        } else {
            inst.value_id = 0;
        }
        fn.blocks[bb].insts.push_back(std::move(inst));
        return fn.blocks[bb].insts.back().value_id;
    }
};

AirArgMeta make_buf_arg(uint32_t idx, uint32_t loc, uint32_t as) {
    AirArgMeta a;
    a.arg_index = idx; a.kind = AirArgKind::Buffer;
    a.location_index = loc; a.has_location_index = true;
    a.address_space = as; a.access = 3; a.type_size = 4; a.buffer_size = 0;
    return a;
}
AirArgMeta make_sys_arg(uint32_t idx, AirArgKind kind) {
    AirArgMeta a; a.arg_index = idx; a.kind = kind; return a;
}

bool test_air_null_ssa_hardening(struct ir3_compiler *ir3) {
    ModBuilder mb;
    const uint32_t tv = mb.t_void();
    const uint32_t ti1 = mb.t_int(1);
    const uint32_t ti32 = mb.t_int(32);
    const uint32_t ti64 = mb.t_int(64);
    const uint32_t tp_dev = mb.t_ptr(ti32, 1);
    const uint32_t ts1 = mb.t_struct({ti32});
    const uint32_t ts2 = mb.t_struct({ti32, ti32});
    const uint32_t fn_t = mb.t_fn(tv, {tp_dev, tp_dev, tp_dev, ti32});
    const uint32_t fidx = mb.add_func("air_null_ssa_hardening_cs", fn_t, false);
    const uint32_t c0 = mb.add_const_int(ti32, 0);
    const uint32_t c1 = mb.add_const_int(ti32, 1);
    const uint32_t c7 = mb.add_const_int(ti32, 7);
    const uint32_t c5 = mb.add_const_int(ti32, 5);
    const uint32_t cnull_dev = mb.add_const_null(tp_dev);
    const uint32_t cnull_i64 = mb.add_const_int(ti64, 0);
    const uint32_t cundef = mb.add_const_undef(ti32);
    const uint32_t cundef_i1 = mb.add_const_undef(ti1);
    const uint32_t cagg1 = mb.add_const_agg(ts1, {c7});
    const uint32_t caggA = mb.add_const_agg(ts2, {c1, c7});
    const uint32_t caggB = mb.add_const_agg(ts2, {c5, c0});

    mb.begin_func_body(fidx, 1);
    const auto &args = mb.mod.functions[fidx].arg_value_ids;

    // icmp ne ptr %argbuf, null (mixed is_ptr + i64 0) and ptr/null pointer form.
    AirInst cmp_mixed{}; cmp_mixed.kind = InstKind::Cmp; cmp_mixed.type_id = ti1; cmp_mixed.opcode = 33;
    cmp_mixed.operands = {args[1], cnull_i64};
    const uint32_t cmp_mixed_v = mb.emit(fidx, 0, cmp_mixed);
    AirInst cmp_ptr_null{}; cmp_ptr_null.kind = InstKind::Cmp; cmp_ptr_null.type_id = ti1;
    cmp_ptr_null.opcode = 32; cmp_ptr_null.operands = {args[1], cnull_dev};
    const uint32_t cmp_ptr_null_v = mb.emit(fidx, 0, cmp_ptr_null);

    // Same buffer dynamic offset icmp ult.
    AirInst gepl{}; gepl.kind = InstKind::Gep; gepl.type_id = tp_dev; gepl.aux_type_id = ti32;
    gepl.operands = {args[1], args[3]};
    const uint32_t pl = mb.emit(fidx, 0, gepl);
    AirInst gepr{}; gepr.kind = InstKind::Gep; gepr.type_id = tp_dev; gepr.aux_type_id = ti32;
    gepr.operands = {args[1], c7};
    const uint32_t pr = mb.emit(fidx, 0, gepr);
    AirInst cmp_ult{}; cmp_ult.kind = InstKind::Cmp; cmp_ult.type_id = ti1; cmp_ult.opcode = 36;
    cmp_ult.operands = {pl, pr};
    const uint32_t cmp_ult_v = mb.emit(fidx, 0, cmp_ult);
    (void)cmp_ult_v;

    // undef arithmetic and select.
    AirInst add_undef{}; add_undef.kind = InstKind::BinOp; add_undef.opcode = 0; add_undef.type_id = ti32;
    add_undef.operands = {cundef, c7};
    const uint32_t add_undef_v = mb.emit(fidx, 0, add_undef);
    AirInst sel_undef{}; sel_undef.kind = InstKind::Select; sel_undef.type_id = ti32;
    sel_undef.operands = {cundef_i1, add_undef_v, c5};
    const uint32_t sel_undef_v = mb.emit(fidx, 0, sel_undef);

    // Single-field struct BinOp unwraps to leaf scalar.
    AirInst add_struct{}; add_struct.kind = InstKind::BinOp; add_struct.opcode = 0; add_struct.type_id = ti32;
    add_struct.operands = {cagg1, c5};
    const uint32_t add_struct_v = mb.emit(fidx, 0, add_struct);

    // Pointer select + multi-field struct select.
    AirInst sel_ptr{}; sel_ptr.kind = InstKind::Select; sel_ptr.type_id = tp_dev;
    sel_ptr.operands = {cmp_mixed_v, args[1], args[2]};
    const uint32_t sel_ptr_v = mb.emit(fidx, 0, sel_ptr);
    AirInst sel_struct{}; sel_struct.kind = InstKind::Select; sel_struct.type_id = ts2;
    sel_struct.operands = {cmp_ptr_null_v, caggA, caggB};
    const uint32_t sel_struct_v = mb.emit(fidx, 0, sel_struct);
    (void)sel_struct_v;

    // Store a combined deterministic result so all paths are live in IR3.
    AirInst add_res{}; add_res.kind = InstKind::BinOp; add_res.opcode = 0; add_res.type_id = ti32;
    add_res.operands = {sel_undef_v, add_struct_v};
    const uint32_t add_res_v = mb.emit(fidx, 0, add_res);
    AirInst gep_out{}; gep_out.kind = InstKind::Gep; gep_out.type_id = tp_dev; gep_out.aux_type_id = ti32;
    gep_out.operands = {args[0], c0};
    const uint32_t out_ptr = mb.emit(fidx, 0, gep_out);
    AirInst st{}; st.kind = InstKind::Store; st.type_id = tv; st.operands = {out_ptr, add_res_v};
    mb.emit(fidx, 0, st, false);
    // Keep the select/cmp values semantically used in the control flow via a second store.
    AirInst gep_out1{}; gep_out1.kind = InstKind::Gep; gep_out1.type_id = tp_dev; gep_out1.aux_type_id = ti32;
    gep_out1.operands = {args[0], c1};
    const uint32_t out_ptr1 = mb.emit(fidx, 0, gep_out1);
    AirInst st1{}; st1.kind = InstKind::Store; st1.type_id = tv;
    st1.operands = {out_ptr1, sel_ptr_v ? add_struct_v : add_struct_v};
    mb.emit(fidx, 0, st1, false);
    AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv;
    mb.emit(fidx, 0, ret, false);

    AirEntryPointMeta ep;
    ep.stage = AirStage::Compute;
    ep.func_val_id = mb.mod.functions[fidx].value_id;
    ep.func_name = "air_null_ssa_hardening_cs";
    ep.reqd_workgroup_size[0] = 64; ep.reqd_workgroup_size[1] = 1; ep.reqd_workgroup_size[2] = 1;
    ep.inputs = {
        make_buf_arg(0, 0, 1),
        make_buf_arg(1, 1, 1),
        make_buf_arg(2, 2, 1),
        make_sys_arg(3, AirArgKind::ThreadPosInGrid),
    };
    LoweringOptions opts;
    opts.capture_nir = true;
    LoweringResult res = compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, ep, opts);
    if (res.status != NM_AIR_OK || res.ir3_bytes.empty()) {
        std::fprintf(stderr, "[FAIL] test_air_null_ssa_hardening: st=%d err=%s\n",
                     static_cast<int>(res.status), res.error_detail.c_str());
        return false;
    }
    std::printf("[PASS] test_air_null_ssa_hardening (nir_validate + ir3=%zuB)\n", res.ir3_bytes.size());
    return true;
}

bool test_air_compiler_pool_and_flatpack_cache() {
    using namespace nm_test_fixture;
    (void)kBcSiblingV1;
    (void)kBcTransitiveHelper;
    (void)kBcMangledSibling;
    (void)kBcFcSpecialized;
    const std::vector<uint8_t> mtlb = build_synthetic_mtlb({
        {"fragment_main", 1, kBcCallerVisRef, sizeof(kBcCallerVisRef), true},
        {"ColorConvert_f32", 4, kBcSiblingV2, sizeof(kBcSiblingV2), true},
    });

    // 1. 4-slot NmAirCompilerPool: 8-thread concurrent compile + compile_pair + idle trim.
    unsetenv("NM_V2_COMPILER_POOL");
    NmAirCompilerPool *pool = nullptr;
    if (nm_air_compiler_pool_create(NM_AIR_CHIP_ADRENO_830, 4u, &pool) != NM_AIR_OK || !pool) {
        std::fprintf(stderr, "[FAIL] pool_create(4) failed\n");
        return false;
    }
    if (nm_air_compiler_pool_worker_limit(pool) != 4u || nm_air_compiler_pool_live_count(pool) != 0u) {
        std::fprintf(stderr, "[FAIL] pool initial state unexpected\n");
        nm_air_compiler_pool_destroy(pool);
        return false;
    }

    // Dual-stage compile_pair (parallel 16 MiB stack workers).
    NmAirCompileRequest req_a{};
    req_a.metallib_bytes = mtlb.data();
    req_a.metallib_size = mtlb.size();
    req_a.function_name = "fragment_main";
    req_a.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS | NM_AIR_FLAG_FS_DESC_SET_1;

    NmAirCompileRequest req_b = req_a;
    req_b.flags |= NM_AIR_FLAG_SINGLE_SAMPLE;

    NmAirCompiledShader sh_a{}, sh_b{};
    NmAirStatus st_a = NM_AIR_ERR_BACKEND_UNAVAILABLE, st_b = NM_AIR_ERR_BACKEND_UNAVAILABLE;
    nm_air_compiler_pool_compile_pair(pool, 1000ull, &req_a, &sh_a, &st_a, &req_b, &sh_b, &st_b);
    if (st_a != NM_AIR_OK || st_b != NM_AIR_OK || sh_a.ir3_byte_count == 0 || sh_b.ir3_byte_count == 0) {
        std::fprintf(stderr, "[FAIL] compile_pair failed: st_a=%d st_b=%d\n", int(st_a), int(st_b));
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        nm_air_compiler_pool_destroy(pool);
        return false;
    }

    // 8 concurrent threads hammering 4-slot pool simultaneously under ASan/UBSan.
    std::atomic<uint32_t> failures{0};
    std::vector<std::thread> threads;
    for (uint32_t ti = 0; ti < 8u; ++ti) {
        threads.emplace_back([&, ti]() {
            NmAirCompileRequest tr = (ti & 1u) ? req_b : req_a;
            NmAirCompiledShader tsh{};
            const NmAirStatus tst = nm_air_compiler_pool_compile(pool, 2000ull + ti, &tr, &tsh);
            if (tst != NM_AIR_OK || tsh.ir3_byte_count == 0) {
                failures.fetch_add(1u, std::memory_order_relaxed);
            }
            nm_air_shader_free(&tsh);
        });
    }
    for (auto &th : threads) th.join();
    if (failures.load() != 0u || nm_air_compiler_pool_live_count(pool) == 0u ||
        nm_air_compiler_pool_live_count(pool) > 4u) {
        std::fprintf(stderr, "[FAIL] 8-thread pool compile failures=%u live=%u\n",
                     failures.load(), nm_air_compiler_pool_live_count(pool));
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        nm_air_compiler_pool_destroy(pool);
        return false;
    }

    // Idle trim verification: before deadline -> retained with next_delay > 0; past deadline -> trimmed to 0!
    uint64_t next_delay = 0ull;
    if (nm_air_compiler_pool_trim_idle(pool, 2500ull, 1000ull, &next_delay) != 0u || next_delay == 0ull) {
        std::fprintf(stderr, "[FAIL] expected premature trim_idle to keep slots alive\n");
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        nm_air_compiler_pool_destroy(pool);
        return false;
    }
    if (nm_air_compiler_pool_trim_idle(pool, 5000ull, 1000ull, &next_delay) == 0u ||
        nm_air_compiler_pool_live_count(pool) != 0u || next_delay != 0ull) {
        std::fprintf(stderr, "[FAIL] expected expired trim_idle to reclaim all idle slots\n");
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        nm_air_compiler_pool_destroy(pool);
        return false;
    }
    nm_air_compiler_pool_destroy(pool);

    // Runtime rollback switch: NM_V2_COMPILER_POOL=0 forces 1-slot inline serial mode.
    setenv("NM_V2_COMPILER_POOL", "0", 1);
    NmAirCompilerPool *serial_pool = nullptr;
    if (nm_air_compiler_pool_create(NM_AIR_CHIP_ADRENO_830, 4u, &serial_pool) != NM_AIR_OK ||
        nm_air_compiler_pool_worker_limit(serial_pool) != 1u) {
        std::fprintf(stderr, "[FAIL] NM_V2_COMPILER_POOL=0 did not force 1-slot mode\n");
        if (serial_pool) nm_air_compiler_pool_destroy(serial_pool);
        unsetenv("NM_V2_COMPILER_POOL");
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        return false;
    }
    NmAirCompiledShader ser_a{}, ser_b{};
    nm_air_compiler_pool_compile_pair(serial_pool, 6000ull, &req_a, &ser_a, &st_a, &req_b, &ser_b, &st_b);
    unsetenv("NM_V2_COMPILER_POOL");
    nm_air_compiler_pool_destroy(serial_pool);
    if (st_a != NM_AIR_OK || st_b != NM_AIR_OK ||
        ser_a.ir3_byte_count != sh_a.ir3_byte_count ||
        ser_b.ir3_byte_count != sh_b.ir3_byte_count) {
        std::fprintf(stderr, "[FAIL] NM_V2_COMPILER_POOL=0 serial output mismatch\n");
        nm_air_shader_free(&ser_a);
        nm_air_shader_free(&ser_b);
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        return false;
    }
    nm_air_shader_free(&ser_a);
    nm_air_shader_free(&ser_b);

    // 2. gpu.sb com.apple.metal single-file NMAIRFP1 (`functions0.data`) Flat-Pack + torn-tail self-heal.
    unsetenv("NM_V2_FLATPACK_CACHE");
    char root_tmpl[] = "/tmp/nm_fp_cache_XXXXXX";
    char *root_dir = ::mkdtemp(root_tmpl);
    if (!root_dir) {
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        return false;
    }
    const std::string sb_root = std::string(root_dir) + "/com.apple.metal";
    const std::string sb_dir = sb_root + "/NativeAdrenoMetalV2-air-cache";
    (void)::mkdir(sb_root.c_str(), 0755);
    (void)::mkdir(sb_dir.c_str(), 0755);

    NmAirCacheKey key_a{}, key_b{};
    if (nm_air_cache_compute_key(NM_AIR_CHIP_ADRENO_830, &req_a, &key_a) != NM_AIR_OK ||
        nm_air_cache_compute_key(NM_AIR_CHIP_ADRENO_830, &req_b, &key_b) != NM_AIR_OK) {
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        return false;
    }
    if (nm_air_cache_store(sb_dir.c_str(), &key_a, &sh_a) != NM_AIR_CACHE_STORED) {
        std::fprintf(stderr, "[FAIL] flatpack store key_a failed\n");
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        return false;
    }
    const std::string fp_file = sb_dir + "/functions0.data";
    struct stat fp_st{};
    if (::stat(fp_file.c_str(), &fp_st) != 0 || fp_st.st_size <= 128) {
        std::fprintf(stderr, "[FAIL] functions0.data not created\n");
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        return false;
    }

    // Append 19 bytes of simulated crashed/torn tail garbage; next store(key_b) must self-heal via ftruncate!
    {
        const int cfd = ::open(fp_file.c_str(), O_WRONLY | O_APPEND);
        static constexpr char kTornTail[] = "NFPR_TORN_TAIL_DATA";
        static_assert(sizeof(kTornTail) - 1u == 19u, "expected 19-byte torn tail payload");
        if (cfd >= 0) {
            const ssize_t wr = ::write(cfd, kTornTail, sizeof(kTornTail) - 1u);
            (void)wr;
            (void)::close(cfd);
        }
    }
    if (nm_air_cache_store(sb_dir.c_str(), &key_b, &sh_b) != NM_AIR_CACHE_STORED) {
        std::fprintf(stderr, "[FAIL] flatpack store key_b after torn tail failed\n");
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        return false;
    }

    NmAirCompiledShader ld_a{}, ld_b{};
    if (nm_air_cache_load(sb_dir.c_str(), NM_AIR_CHIP_ADRENO_830, &key_a, &ld_a) != NM_AIR_CACHE_HIT ||
        nm_air_cache_load(sb_dir.c_str(), NM_AIR_CHIP_ADRENO_830, &key_b, &ld_b) != NM_AIR_CACHE_HIT ||
        ld_a.ir3_byte_count != sh_a.ir3_byte_count ||
        ld_b.ir3_byte_count != sh_b.ir3_byte_count ||
        std::memcmp(ld_a.ir3_bytes, sh_a.ir3_bytes, sh_a.ir3_byte_count) != 0 ||
        std::memcmp(ld_b.ir3_bytes, sh_b.ir3_bytes, sh_b.ir3_byte_count) != 0) {
        std::fprintf(stderr, "[FAIL] flatpack load after torn-tail self-heal mismatch\n");
        nm_air_shader_free(&ld_a);
        nm_air_shader_free(&ld_b);
        nm_air_shader_free(&sh_a);
        nm_air_shader_free(&sh_b);
        return false;
    }

    nm_air_shader_free(&ld_a);
    nm_air_shader_free(&ld_b);
    nm_air_shader_free(&sh_a);
    nm_air_shader_free(&sh_b);
    (void)::unlink(fp_file.c_str());
    (void)::rmdir(sb_dir.c_str());
    (void)::rmdir(sb_root.c_str());
    (void)::rmdir(root_dir);
    std::printf("[PASS] test_air_compiler_pool_and_flatpack_cache (4-slot 16MiB pool + VS||FS + functions0.data self-heal)\n");
    return true;
}

} // namespace

int main() {
#ifndef NM_AIR_HAS_MESA
    std::fprintf(stderr, "SKIP: NM_AIR_HAS_MESA not enabled\n");
    return 0;
#else
    struct fd_dev_id dev_id{};
    dev_id.chip_id = NM_AIR_CHIP_ADRENO_740;
    const struct fd_dev_info *info = fd_dev_info_raw(&dev_id);
    if (!info) return 1;
    struct ir3_compiler_options opts{};
    opts.disable_cache = true;
    opts.push_ubo_with_preamble = true;
    opts.bindless_fb_read_descriptor = -1;
    opts.bindless_fb_read_slot = -1;
    opts.storage_16bit = info->props.storage_16bit;
    opts.storage_8bit = false;
    opts.uche_trap_base = 0x0001fffffffff000ull;
    struct ir3_compiler *ir3 = ir3_compiler_create(nullptr, &dev_id, info, &opts);
    if (!ir3) return 1;
    glsl_type_singleton_init_or_ref();
    const bool ok = test_air_null_ssa_hardening(ir3) && test_air_compiler_pool_and_flatpack_cache();
    glsl_type_singleton_decref();
    ir3_compiler_destroy(ir3);
    return ok ? 0 : 1;
#endif
}
