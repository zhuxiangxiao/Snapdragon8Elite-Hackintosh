// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "air_to_nir_internal.hpp"
#include "air_to_nir/mtlb_parser.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef NM_AIR_HAS_MESA
extern "C" {
#include "util/half_float.h"
/* Weak fallbacks for optional out-of-tree Mesa ir3 tuning hooks so NativeMetal
 * compiles and links cleanly against stock pinned Mesa as well as patched trees.
 * Return type of ir3_nir_cap_icache_loop_unroll matches Mesa ir3_nir.h (`bool`). */
__attribute__((weak)) void ir3_sched_set_tight_sy_cap(int cap) { (void)cap; }
__attribute__((weak)) bool ir3_nir_cap_icache_loop_unroll(nir_shader *nir) {
    (void)nir;
    return false;
}
}
#endif

namespace nm::air {

#ifdef NM_AIR_HAS_MESA
namespace {

std::string nir_to_string(nir_shader *s) {
    char *buf = nullptr;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) return {};
    nir_print_shader(s, f);
    std::fclose(f);
    std::string out(buf ? buf : "", len);
    std::free(buf);
    return out;
}

uint32_t stage_to_cabi(AirStage st) {
    switch (st) {
        case AirStage::Vertex:   return NM_AIR_STAGE_VERTEX;
        case AirStage::Fragment: return NM_AIR_STAGE_FRAGMENT;
        case AirStage::Compute:  return NM_AIR_STAGE_COMPUTE;
        case AirStage::Visible:  return NM_AIR_STAGE_VISIBLE;
        default:                 return NM_AIR_STAGE_UNKNOWN;
    }
}

void format_io_tag(const std::string &tag, char dst[64]) {
    if (tag.size() < 64u) {
        std::snprintf(dst, 64u, "%s", tag.c_str());
        return;
    }
    uint8_t digest[32]{};
    sha256_bytes(reinterpret_cast<const uint8_t *>(tag.data()), tag.size(), digest);
    static constexpr char kHex[] = "0123456789abcdef";
    std::memcpy(dst, tag.data(), 45u);
    dst[45] = '#';
    for (size_t i = 0; i < 8u; ++i) {
        dst[46u + i * 2u] = kHex[(digest[i] >> 4) & 0xFu];
        dst[46u + i * 2u + 1u] = kHex[digest[i] & 0xFu];
    }
    dst[62] = '\0';
}

void mark_readonly_global_loads(nir_shader *nir) {
    static const bool s_enable = []() {
        const char *e = std::getenv("NM_AIR_PREAMBLE_GLOBAL_OPT");
        return !e || !e[0] || e[0] != '0';
    }();
    if (!s_enable) return;

    bool has_global_write = false;
    nir_foreach_function_impl (impl, nir) {
        nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
                if (op == nir_intrinsic_store_global ||
                    op == nir_intrinsic_global_atomic ||
                    op == nir_intrinsic_global_atomic_swap ||
                    op == nir_intrinsic_store_ssbo ||
                    op == nir_intrinsic_ssbo_atomic ||
                    op == nir_intrinsic_ssbo_atomic_swap) {
                    has_global_write = true;
                    break;
                }
            }
            if (has_global_write) break;
        }
        if (has_global_write) break;
    }
    nir_foreach_function_impl (impl, nir) {
        nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic == nir_intrinsic_load_global) {
                    unsigned acc = static_cast<unsigned>(nir_intrinsic_access(intr));
                    if (!has_global_write) {
                        acc |= ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER;
                    }
                    /* G-P0-11: Never set ACCESS_CAN_SPECULATE on raw 64-bit load_global pointers:
                     * hoisting an unvalidated Tier-2 argument-buffer pointer into the preamble
                     * triggers an SMMU translation fault when active lanes bypassed the load. */
                    nir_intrinsic_set_access(intr, static_cast<enum gl_access_qualifier>(acc));
                }
            }
        }
    }
}

// Peel small constant 32-bit field offsets out of i2i64/u2u64(iadd/ior(dyn32, imm))
// in load_global/store_global address expressions so Mesa's nir_opt_load_store_vectorize
// coalesces scalar struct/matrix loads into vec4 ldg and ir3 uses hardware imm offsets.
void peel_global_const_offset(nir_shader *nir) {
    static const bool s_enable = []() {
        const char *e = std::getenv("NM_AIR_PEEL_GLOBAL_OFF");
        return !e || !e[0] || e[0] != '0';
    }();
    if (!s_enable) return;

    auto extract_peelable_off32 = [](nir_def *ext_def,
                                     nir_op &out_ext_op,
                                     nir_def *&out_dyn32,
                                     uint64_t &out_k) -> bool {
        if (!ext_def || ext_def->bit_size != 64 || ext_def->num_components != 1) return false;
        nir_instr *ei = nir_def_instr(ext_def);
        if (!ei || ei->type != nir_instr_type_alu) return false;
        nir_alu_instr *ealu = nir_instr_as_alu(ei);
        if (ealu->op != nir_op_i2i64 && ealu->op != nir_op_u2u64) return false;
        nir_def *in32 = ealu->src[0].src.ssa;
        if (!in32 || in32->bit_size != 32 || in32->num_components != 1) return false;
        nir_instr *ii = nir_def_instr(in32);
        if (!ii || ii->type != nir_instr_type_alu) return false;
        nir_alu_instr *ialu = nir_instr_as_alu(ii);
        if (ialu->op != nir_op_iadd && ialu->op != nir_op_ior) return false;

        int const_idx = -1;
        uint32_t k = 0;
        for (int s = 0; s < 2; ++s) {
            if (nir_src_is_const(ialu->src[s].src)) {
                const uint32_t v = nir_src_as_uint(ialu->src[s].src);
                if (v > 0u && v <= 65536u) {
                    const_idx = s;
                    k = v;
                    break;
                }
            }
        }
        if (const_idx < 0) return false;
        nir_def *dyn = ialu->src[1 - const_idx].src.ssa;
        if (!dyn || dyn->bit_size != 32 || dyn->num_components != 1) return false;

        if (ialu->op == nir_op_ior) {
            // Only peel ior(dyn, k) when dyn's low bits covering k are provably zero.
            nir_instr *di = nir_def_instr(dyn);
            if (!di || di->type != nir_instr_type_alu) return false;
            nir_alu_instr *dalu = nir_instr_as_alu(di);
            bool disjoint = false;
            if (dalu->op == nir_op_ishl && nir_src_is_const(dalu->src[1].src)) {
                const uint32_t sh = nir_src_as_uint(dalu->src[1].src) & 31u;
                disjoint = (sh < 32u && k < (1u << sh));
            } else if (dalu->op == nir_op_iand) {
                for (int s = 0; s < 2; ++s) {
                    if (nir_src_is_const(dalu->src[s].src)) {
                        const uint32_t mask = nir_src_as_uint(dalu->src[s].src);
                        if ((mask & k) == 0u) {
                            disjoint = true;
                            break;
                        }
                    }
                }
            }
            if (!disjoint) return false;
        }

        out_ext_op = ealu->op;
        out_dyn32 = dyn;
        out_k = static_cast<uint64_t>(k);
        return true;
    };

    bool progress = false;
    nir_foreach_function_impl (impl, nir) {
        bool impl_progress = false;
        nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                nir_src *addr_src = nullptr;
                if (intr->intrinsic == nir_intrinsic_load_global) {
                    addr_src = &intr->src[0];
                } else if (intr->intrinsic == nir_intrinsic_store_global) {
                    addr_src = &intr->src[1];
                } else {
                    continue;
                }
                nir_def *addr = addr_src->ssa;
                if (!addr || addr->bit_size != 64 || addr->num_components != 1) continue;
                nir_instr *ai = nir_def_instr(addr);
                if (!ai || ai->type != nir_instr_type_alu) continue;
                nir_alu_instr *aalu = nir_instr_as_alu(ai);
                if (aalu->op != nir_op_iadd) continue;

                nir_op ext_op = nir_op_i2i64;
                nir_def *dyn32 = nullptr;
                nir_def *base64 = nullptr;
                uint64_t k = 0;
                if (extract_peelable_off32(aalu->src[1].src.ssa, ext_op, dyn32, k)) {
                    base64 = aalu->src[0].src.ssa;
                } else if (extract_peelable_off32(aalu->src[0].src.ssa, ext_op, dyn32, k)) {
                    base64 = aalu->src[1].src.ssa;
                } else {
                    continue;
                }
                if (!base64 || base64->bit_size != 64 || base64->num_components != 1) continue;

                nir_builder b = nir_builder_at(nir_before_instr(instr));
                nir_def *ext = (ext_op == nir_op_i2i64) ? nir_i2i64(&b, dyn32) : nir_u2u64(&b, dyn32);
                nir_def *new_base = nir_iadd(&b, base64, ext);
                nir_def *new_addr = nir_iadd_imm(&b, new_base, k);
                nir_src_rewrite(addr_src, new_addr);
                impl_progress = true;
            }
        }
        if (impl_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            progress = true;
        }
    }
    if (progress) {
        nir_opt_copy_prop(nir);
        nir_opt_constant_folding(nir);
        nir_opt_algebraic(nir);
        nir_opt_cse(nir);
        nir_opt_dce(nir);
    }
}

static bool extract_const_ssbo_slot(const nir_src &src, uint32_t &out_slot) {
    if (nir_src_is_const(src)) {
        out_slot = nir_src_as_uint(src);
        return out_slot < 64u;
    }
    if (src.ssa && nir_def_instr(src.ssa) &&
        nir_def_instr(src.ssa)->type == nir_instr_type_intrinsic) {
        const nir_intrinsic_instr *bi = nir_instr_as_intrinsic(nir_def_instr(src.ssa));
        if (bi->intrinsic == nir_intrinsic_bindless_resource_ir3 && nir_src_is_const(bi->src[0])) {
            out_slot = nir_src_as_uint(bi->src[0]);
            return out_slot < 64u;
        }
    }
    return false;
}

// A read-only buffer load may be reordered when nothing in the shader writes buffer or image memory,
// OR (when NM_AIR_RO_SSBO_ISAM != 0, default on) when a shader has no device-scope memory barrier,
// no atomics, and no global/unknown-slot stores, and the load targets an explicitly read-only
// (`const device`) binding slot that is never written by any store_ssbo in this shader.
// ACCESS_CAN_REORDER lets Mesa ir3 route scalar/vec2 reads through the 64 KiB/SP TPL1 L1 cache
// (`isam.v`) and hoist uniform reads into the shader preamble (`shps`), while keeping wide
// vec3/vec4 streaming loads on UCHE `ldib`.
void promote_readonly_ssbo_can_reorder(nir_shader *nir) {
    const char *env = std::getenv("NM_AIR_RO_SSBO_ISAM");
    const bool allow_disjoint_ro_isam = (!env || !env[0] || env[0] != '0');

    bool has_any_write = false;
    bool has_device_barrier = false;
    bool has_atomic = false;
    bool has_global_or_unknown_store = false;
    uint64_t written_ssbo_slots = 0ULL;

    nir_foreach_function_impl (impl, nir) {
        nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                switch (intr->intrinsic) {
                    case nir_intrinsic_store_ssbo: {
                        has_any_write = true;
                        uint32_t slot = 0u;
                        if (extract_const_ssbo_slot(intr->src[1], slot)) {
                            written_ssbo_slots |= (1ULL << slot);
                        } else {
                            has_global_or_unknown_store = true;
                        }
                        break;
                    }
                    case nir_intrinsic_store_global:
                    case nir_intrinsic_store_global_2x32:
                    case nir_intrinsic_store_ssbo_ir3:
                        has_any_write = true;
                        has_global_or_unknown_store = true;
                        break;
                    case nir_intrinsic_image_store:
                    case nir_intrinsic_bindless_image_store:
                        has_any_write = true;
                        break;
                    case nir_intrinsic_ssbo_atomic:
                    case nir_intrinsic_ssbo_atomic_swap:
                    case nir_intrinsic_global_atomic:
                    case nir_intrinsic_global_atomic_swap:
                    case nir_intrinsic_image_atomic:
                    case nir_intrinsic_image_atomic_swap:
                    case nir_intrinsic_bindless_image_atomic:
                    case nir_intrinsic_bindless_image_atomic_swap:
                        has_any_write = true;
                        has_atomic = true;
                        break;
                    case nir_intrinsic_barrier: {
                        const uint32_t modes = static_cast<uint32_t>(nir_intrinsic_memory_modes(intr));
                        if (modes & (nir_var_mem_ssbo | nir_var_mem_global)) {
                            has_device_barrier = true;
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
        }
    }

    if (has_any_write &&
        (!allow_disjoint_ro_isam || has_device_barrier || has_atomic || has_global_or_unknown_store)) {
        return;
    }

    nir_foreach_function_impl (impl, nir) {
        nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_load_ssbo) continue;
                const enum gl_access_qualifier acc = nir_intrinsic_access(intr);
                if ((acc & ACCESS_NON_WRITEABLE) && !(acc & ACCESS_CAN_REORDER)) {
                    if (has_any_write) {
                        uint32_t slot = 0u;
                        if (!extract_const_ssbo_slot(intr->src[0], slot) ||
                            (written_ssbo_slots & (1ULL << slot)) != 0ULL) {
                            continue;
                        }
                        if (intr->def.num_components > 2u) {
                            continue;
                        }
                    }
                    nir_intrinsic_set_access(intr, static_cast<enum gl_access_qualifier>(acc | ACCESS_CAN_REORDER));
                }
            }
        }
    }
}

bool count_ssa_def_cb(nir_def *def, void *state) {
    (void)def;
    (*static_cast<uint64_t *>(state))++;
    return true;
}

bool exceeds_ir3_spill_matrix_budget(const nir_shader *nir,
                                     uint64_t limit,
                                     const char *phase,
                                     std::string &detail) {
    nir_foreach_function_impl(impl, nir) {
        uint64_t nblocks = 0u;
        uint64_t ndefs = 0u;
        nir_foreach_block(block, impl) {
            ++nblocks;
            nir_foreach_instr(instr, block) {
                nir_foreach_def(instr, count_ssa_def_cb, &ndefs);
            }
        }
        if (ir3_spill_matrix_exceeds_budget(nblocks, ndefs, limit)) {
            detail = std::string("IR3 spill-matrix complexity budget exceeded (") + phase +
                     ", blocks=" + std::to_string(nblocks) +
                     ", defs=" + std::to_string(ndefs) +
                     ", limit=" + std::to_string(limit) + ")";
            return true;
        }
    }
    return false;
}

// Greatest-fixed-point pass that collapses closed SSA cycles of `phi`, `csel`, `mov`, `vec`,
// and `pack`/`unpack` instructions whose only external inputs are `nir_undef`.
// Mesa's `nir_opt_remove_phis` only inspects one phi at a time and `nir_opt_undef` refuses to
// replace `nir_undef` when any user is a `phi`. In shaders with structured-CFG state machines
// (e.g., VideoToolbox's `VTMTSComputeFunction` 3-plane `v0a8` path), mutually-recursive loop
// phis seeded solely by `nir_undef` survive all the way into `ir3` as uninitialized hardware
// registers reading stale Adreno SP register-file state from prior dispatches.
// Collapsing provably pure-undef cycles to `nir_undef` lets `nir_opt_undef` + `nir_opt_algebraic`
// fold dead FP comparisons (matching LLVM's `InstSimplify` / `SCCP`) and eliminates the dead CF.
bool is_undef_forwarding_alu(nir_op op) {
    if (nir_op_is_selection(op) || nir_op_is_vec_or_mov(op)) return true;
    switch (op) {
        case nir_op_pack_32_2x16:
        case nir_op_pack_32_2x16_split:
        case nir_op_pack_32_4x8:
        case nir_op_pack_32_4x8_split:
        case nir_op_pack_64_2x32:
        case nir_op_pack_64_2x32_split:
        case nir_op_pack_64_4x16:
        case nir_op_unpack_32_2x16:
        case nir_op_unpack_32_2x16_split_x:
        case nir_op_unpack_32_2x16_split_y:
        case nir_op_unpack_32_4x8:
        case nir_op_unpack_64_2x32:
        case nir_op_unpack_64_2x32_split_x:
        case nir_op_unpack_64_2x32_split_y:
        case nir_op_unpack_64_4x16:
            return true;
        default:
            return false;
    }
}

bool opt_undef_phi_cycles(nir_shader *nir) {
    bool any_progress = false;
    nir_foreach_function_impl (impl, nir) {
        nir_index_ssa_defs(impl);
        const uint32_t num_defs = impl->ssa_alloc;
        if (num_defs == 0u) continue;

        std::vector<uint8_t> is_undef(num_defs, 0u);
        std::vector<nir_instr *> candidates;
        candidates.reserve(64u);

        nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
                if (instr->type == nir_instr_type_undef) {
                    nir_undef_instr *u = nir_instr_as_undef(instr);
                    if (u->def.index < num_defs) is_undef[u->def.index] = 1u;
                } else if (instr->type == nir_instr_type_phi) {
                    nir_phi_instr *phi = nir_instr_as_phi(instr);
                    if (phi->def.index < num_defs && !exec_list_is_empty(&phi->srcs)) {
                        is_undef[phi->def.index] = 1u;
                        candidates.push_back(instr);
                    }
                } else if (instr->type == nir_instr_type_alu) {
                    nir_alu_instr *alu = nir_instr_as_alu(instr);
                    if (alu->def.index < num_defs && is_undef_forwarding_alu(alu->op)) {
                        is_undef[alu->def.index] = 1u;
                        candidates.push_back(instr);
                    }
                }
            }
        }

        if (candidates.empty()) continue;

        bool changed = true;
        while (changed) {
            changed = false;
            for (nir_instr *instr : candidates) {
                if (instr->type == nir_instr_type_phi) {
                    nir_phi_instr *phi = nir_instr_as_phi(instr);
                    if (!is_undef[phi->def.index]) continue;
                    nir_foreach_phi_src (src, phi) {
                        if (!src->src.ssa || src->src.ssa->index >= num_defs ||
                            !is_undef[src->src.ssa->index]) {
                            is_undef[phi->def.index] = 0u;
                            changed = true;
                            break;
                        }
                    }
                } else {
                    nir_alu_instr *alu = nir_instr_as_alu(instr);
                    if (!is_undef[alu->def.index]) continue;
                    const unsigned n = nir_op_infos[alu->op].num_inputs;
                    const unsigned start = nir_op_is_selection(alu->op) ? 1u : 0u;
                    for (unsigned i = start; i < n; ++i) {
                        nir_def *s = alu->src[i].src.ssa;
                        if (!s || s->index >= num_defs || !is_undef[s->index]) {
                            is_undef[alu->def.index] = 0u;
                            changed = true;
                            break;
                        }
                    }
                }
            }
        }

        bool impl_progress = false;
        nir_builder b = nir_builder_at(nir_before_impl(impl));
        for (nir_instr *instr : candidates) {
            nir_def *def = (instr->type == nir_instr_type_phi)
                               ? &nir_instr_as_phi(instr)->def
                               : &nir_instr_as_alu(instr)->def;
            if (!is_undef[def->index]) continue;
            b.cursor = nir_before_impl(impl);
            nir_def *u = nir_undef(&b, def->num_components, def->bit_size);
            nir_def_rewrite_uses(def, u);
            nir_instr_remove(instr);
            impl_progress = true;
        }
        if (impl_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            any_progress = true;
        }
    }
    return any_progress;
}

// v445: On Adreno 740/750/830 (`has_shfl = true`, `has_getfiberid = true`, `chip_id >= 0x43050000`),
// replace pure-ALU fragment shaders' 2x2 quad derivatives (`ddx`/`ddy`/`fwidth`, which execute as
// `cat5` TP instructions and cause heavy TPL1 stalls in WindowServer Liquid Glass rounded-rect SDF
// passes) with SP-internal `shfl.xor` (`cat6` short-sync `(ss)`) + `fsub` (+ sign bit xor from
// `getfiberid`, which `nir_opt_algebraic` eliminates completely under `fabs` for `fwidth`).
// Scoped strictly to fragment shaders with >= 2 derivatives and zero implicit-LOD texture ops,
// discards, or quad intrinsics so `ir3_legalize` never emits an early `(eq)` before `shfl`.
bool lower_fs_deriv_to_shfl_xor(nir_shader *nir, uint32_t chip_id) {
    static const bool s_disable = []() {
        const char *e = std::getenv("NM_AIR_NO_SHFL_DERIV");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    static const bool s_force_fine = []() {
        const char *e = std::getenv("NM_AIR_FORCE_FINE_DERIV");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    if (s_disable || s_force_fine || !nir || nir->info.stage != MESA_SHADER_FRAGMENT ||
        chip_id < 0x43050000u) {
        return false;
    }

    unsigned deriv_cnt = 0;
    bool eligible = true;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(blk, impl) {
            nir_foreach_instr(ins, blk) {
                if (ins->type == nir_instr_type_tex) {
                    const nir_tex_instr *tex = nir_instr_as_tex(ins);
                    if (tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
                        tex->op == nir_texop_lod || tex->op == nir_texop_tg4) {
                        eligible = false;
                        break;
                    }
                } else if (ins->type == nir_instr_type_intrinsic) {
                    const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(ins);
                    switch (intr->intrinsic) {
                    case nir_intrinsic_ddx:
                    case nir_intrinsic_ddy:
                    case nir_intrinsic_ddx_coarse:
                    case nir_intrinsic_ddy_coarse:
                        if (intr->def.bit_size != 32u || intr->src[0].ssa->bit_size != 32u) {
                            eligible = false;
                            break;
                        }
                        ++deriv_cnt;
                        break;
                    case nir_intrinsic_ddx_fine:
                    case nir_intrinsic_ddy_fine:
                    case nir_intrinsic_demote:
                    case nir_intrinsic_demote_if:
                    case nir_intrinsic_terminate:
                    case nir_intrinsic_terminate_if:
                    case nir_intrinsic_quad_broadcast:
                    case nir_intrinsic_quad_swap_horizontal:
                    case nir_intrinsic_quad_swap_vertical:
                    case nir_intrinsic_quad_swap_diagonal:
                        eligible = false;
                        break;
                    default:
                        break;
                    }
                }
            }
            if (!eligible) break;
        }
        if (!eligible) break;
    }
    if (!eligible || deriv_cnt < 2u) return false;

    bool changed = false;
    nir_foreach_function_impl(impl, nir) {
        nir_builder b = nir_builder_create(impl);
        b.cursor = nir_before_impl(impl);
        nir_def *lane = nir_load_subgroup_invocation(&b);
        nir_def *sign_x = nir_ishl_imm(&b, nir_iand_imm(&b, lane, 1), 31);
        nir_def *sign_y = nir_ishl_imm(&b, nir_iand_imm(&b, lane, 2), 30);

        nir_foreach_block(blk, impl) {
            nir_foreach_instr_safe(ins, blk) {
                if (ins->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(ins);
                const bool is_x = (intr->intrinsic == nir_intrinsic_ddx ||
                                   intr->intrinsic == nir_intrinsic_ddx_coarse);
                const bool is_y = (intr->intrinsic == nir_intrinsic_ddy ||
                                   intr->intrinsic == nir_intrinsic_ddy_coarse);
                if (!is_x && !is_y) continue;

                b.cursor = nir_before_instr(ins);
                nir_def *src = intr->src[0].ssa;
                const unsigned ncomp = src->num_components;
                nir_def *mask = nir_imm_int(&b, is_y ? 2 : 1);
                nir_def *sign = is_y ? sign_y : sign_x;
                nir_def *comps[NIR_MAX_VEC_COMPONENTS]{};
                for (unsigned c = 0; c < ncomp; ++c) {
                    nir_def *sc = (ncomp == 1u) ? src : nir_channel(&b, src, c);
                    nir_def *peer = _nir_build_shuffle_xor(&b, sc, mask);
                    nir_def *diff = nir_fsub(&b, peer, sc);
                    comps[c] = nir_ixor(&b, diff, sign);
                }
                nir_def *res = (ncomp == 1u) ? comps[0] : nir_vec(&b, comps, ncomp);
                nir_def_replace(&intr->def, res);
                changed = true;
            }
        }
        if (changed) {
            nir_progress(true, impl, nir_metadata_control_flow);
        }
    }
    if (changed) {
        nir->info.fs.require_full_quads = true;
        nir_opt_algebraic(nir);
        nir_opt_cse(nir);
        nir_opt_dce(nir);
    }
    return changed;
}

bool run_frontend_nir_passes(nir_shader *nir,
                             std::string &budget_err,
                             uint32_t chip_id = 0u,
                             bool *out_used_shfl_deriv = nullptr) {
    promote_readonly_ssbo_can_reorder(nir);
    mark_readonly_global_loads(nir);
    nir_lower_global_vars_to_local(nir);
    nir_opt_deref(nir);
    nir_opt_find_array_copies(nir);
    nir_opt_copy_prop_vars(nir);
    nir_opt_dead_write_vars(nir);
    nir_split_var_copies(nir);
    nir_lower_var_copies(nir);
    nir_opt_copy_prop_vars(nir);
    nir_opt_combine_stores(nir, nir_var_all);
    nir_lower_vars_to_ssa(nir);
    nir_remove_dead_variables(nir, nir_var_function_temp, nullptr);

    nir_lower_system_values(nir);
    if (nir->info.stage == MESA_SHADER_COMPUTE) {
        nir_lower_compute_system_values_options cs_opts{};
        // Preserve nir_intrinsic_load_base_workgroup_id (IR3_DP_CS(base_group_x..z) = c1.xyz),
        // which NativeMetal uses to pass exact non-uniform dispatchThreads (W,H,D) for [[threads_per_grid]].
        // Note: AirArgKind::ThreadPosInGrid lowers directly to wgid * wgs + lid so gid never adds base_group!
        cs_opts.has_base_workgroup_id = true;
        nir_lower_compute_system_values(nir, &cs_opts);
    }

    nir_opt_peephole_select_options peephole_opts{};
    peephole_opts.limit = 16;
    peephole_opts.indirect_load_ok = true;
    peephole_opts.expensive_alu_ok = true;

    // Force unrolling of loops with indirect accesses to function-local arrays so nested tile
    // loops promote to SSA rather than lowering to relative GPR loads (`mov r_full, r<a0.x + K>`),
    // which suffer a +4-cycle MERGEDREGS half-register read-after-write hazard on Adreno 740/750.
    if (nir->options && (nir->options->force_indirect_unrolling & nir_var_function_temp) == 0) {
        nir_shader_compiler_options *custom_opts = ralloc(nir, nir_shader_compiler_options);
        if (custom_opts) {
            *custom_opts = *nir->options;
            custom_opts->force_indirect_unrolling = static_cast<nir_variable_mode>(
                custom_opts->force_indirect_unrolling | nir_var_function_temp);
            nir->options = custom_opts;
        }
    }

    for (int iter = 0; iter < 8; ++iter) {
        bool progress = false;
        progress |= nir_opt_copy_prop(nir);
        progress |= nir_opt_constant_folding(nir);
        progress |= nir_opt_algebraic(nir);
        progress |= nir_opt_peephole_select(nir, &peephole_opts);
        progress |= nir_opt_intrinsics(nir);
        progress |= nir_opt_shrink_vectors(nir, false);
        progress |= nir_opt_dce(nir);
        progress |= nir_opt_cse(nir);
        progress |= nir_opt_dead_cf(nir);
        progress |= nir_opt_if(nir, nir_opt_if_optimize_phi_true_false);
        if (nir_opt_loop(nir)) {
            progress = true;
            nir_opt_copy_prop(nir);
            nir_opt_dce(nir);
        }
        if (nir_opt_loop_unroll(nir)) {
            progress = true;
            nir_opt_constant_folding(nir);
            nir_opt_deref(nir);
            nir_opt_copy_prop_vars(nir);
            nir_opt_dead_write_vars(nir);
            nir_split_var_copies(nir);
            nir_lower_var_copies(nir);
            nir_opt_combine_stores(nir, nir_var_function_temp);
            nir_lower_vars_to_ssa(nir);
            nir_remove_dead_variables(nir, nir_var_function_temp, nullptr);
            const uint64_t pre_limit = ir3_spill_matrix_limit_for_stage(
                nir->info.stage == MESA_SHADER_COMPUTE, false);
            if (exceeds_ir3_spill_matrix_budget(nir, pre_limit, "post-unroll", budget_err)) {
                return false;
            }
        }
        progress |= nir_opt_remove_phis(nir);
        progress |= opt_undef_phi_cycles(nir);
        progress |= nir_opt_undef(nir);
        if (!progress) break;
    }

    // Lower any remaining runtime-indexed local arrays (up to 128 elements) to if-else trees so
    // ir3_finalize_nir never lowers them to relative GPR (`r<a0.x + K>`) accesses.
    if (!exec_list_is_empty(&nir_shader_get_entrypoint(nir)->locals)) {
        if (nir_lower_indirect_derefs_to_if_else_trees(nir, nir_var_function_temp, 128)) {
            nir_opt_deref(nir);
            nir_opt_copy_prop_vars(nir);
            nir_opt_dead_write_vars(nir);
            nir_split_var_copies(nir);
            nir_lower_var_copies(nir);
            nir_opt_combine_stores(nir, nir_var_function_temp);
            nir_lower_vars_to_ssa(nir);
            nir_remove_dead_variables(nir, nir_var_function_temp, nullptr);
            for (int iter = 0; iter < 4; ++iter) {
                bool progress = false;
                progress |= nir_opt_copy_prop(nir);
                progress |= nir_opt_constant_folding(nir);
                progress |= nir_opt_algebraic(nir);
                progress |= nir_opt_peephole_select(nir, &peephole_opts);
                progress |= nir_opt_intrinsics(nir);
                progress |= nir_opt_shrink_vectors(nir, false);
                progress |= nir_opt_dce(nir);
                progress |= nir_opt_cse(nir);
                progress |= nir_opt_dead_cf(nir);
                progress |= nir_opt_if(nir, nir_opt_if_optimize_phi_true_false);
                progress |= nir_opt_remove_phis(nir);
                progress |= opt_undef_phi_cycles(nir);
                progress |= nir_opt_undef(nir);
                if (!progress) break;
            }
        }
    }

    mark_readonly_global_loads(nir);
    peel_global_const_offset(nir);

    if (lower_fs_deriv_to_shfl_xor(nir, chip_id)) {
        if (out_used_shfl_deriv) *out_used_shfl_deriv = true;
    }

    // Sink constants, copies, and UBO loads into their consuming basic blocks to shorten live
    // ranges and skip cold-branch loads before SSBO sub-16 lowering and ir3_finalize_nir.
    nir_opt_sink(nir, static_cast<nir_move_options>(
                          nir_move_const_undef | nir_move_copies | nir_move_load_ubo));

    const uint64_t pre_limit = ir3_spill_matrix_limit_for_stage(
        nir->info.stage == MESA_SHADER_COMPUTE, false);
    if (exceeds_ir3_spill_matrix_budget(nir, pre_limit, "pre-finalize", budget_err)) {
        return false;
    }
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    return true;
}

// NativeMetal packs a single FMT6_16_UINT SSBO descriptor (kElemSize=2, 2B-aligned gpu_va,
// no dedicated FMT6_8_UINT slot+1 descriptor). Mesa ir3_a6xx.c emits ldib/stib.b.typed.1d.u16
// (shift=0) for any 8-bit SSBO, which indexes 2-byte elements by byte offset (2x wrong offset,
// OOB zero for the second half of the buffer). Lower all 8-bit and sub-2B-aligned SSBO accesses
// before ir3_finalize_nir so every SSBO intrinsic reaching ir3 has bit_size >= 16 and align >= 2.
nir_mem_access_size_align nm_ssbo_no8bit_size_align(nir_intrinsic_op intrin,
                                                    uint8_t bytes,
                                                    uint8_t bit_size,
                                                    uint32_t align_mul,
                                                    uint32_t align_offset,
                                                    bool offset_is_const,
                                                    enum gl_access_qualifier access,
                                                    const void *cb_data) {
    (void)offset_is_const;
    (void)access;
    (void)cb_data;
    const uint32_t combined = nir_combined_align(align_mul, align_offset);

    if (bit_size == 16u && combined >= 2u && (bytes & 1u) == 0u) {
        const uint8_t nc = static_cast<uint8_t>(std::max<uint32_t>(1u, std::min<uint32_t>(bytes / 2u, 4u)));
        return nir_mem_access_size_align{nc, 16u, 2u, nir_mem_access_shift_method_scalar};
    }

    if (bytes >= 4u && combined >= 4u) {
        const uint8_t nc = static_cast<uint8_t>(std::max<uint32_t>(1u, std::min<uint32_t>(bytes / 4u, 4u)));
        return nir_mem_access_size_align{nc, 32u, 4u, nir_mem_access_shift_method_scalar};
    }

    if (bytes >= 2u && combined >= 2u) {
        const uint8_t nc = static_cast<uint8_t>(std::max<uint32_t>(1u, std::min<uint32_t>(bytes / 2u, 4u)));
        return nir_mem_access_size_align{nc, 16u, 2u, nir_mem_access_shift_method_scalar};
    }

    if (intrin == nir_intrinsic_load_ssbo) {
        // Odd/1B or align==1 load: align down to 2B (FMT6_16_UINT elem) and extract byte(s).
        // Because descriptors_a740.cpp uses elements=(size_bytes+1)/2, (byte_off>>1) < elements
        // is guaranteed in-bounds for every valid byte of any buffer with size_bytes >= 1.
        return nir_mem_access_size_align{1u, 16u, 2u, nir_mem_access_shift_method_scalar};
    }

    // Sub-16-bit (1B) or align==1 store: lower via 32-bit ssbo_atomic AND+OR so adjacent bytes
    // are preserved atomically and no stib.b.typed.1d.u16 is ever emitted.
    return nir_mem_access_size_align{1u, 32u, 4u, nir_mem_access_shift_method_scalar};
}

void lower_ssbo_sub16_and_unaligned(nir_shader *nir) {
    nir_lower_mem_access_bit_sizes_options opts{};
    opts.callback = nm_ssbo_no8bit_size_align;
    opts.modes = nir_var_mem_ssbo;
    opts.may_lower_unaligned_stores_to_atomics = true;
    opts.cb_data = nullptr;
    if (nir_lower_mem_access_bit_sizes(nir, &opts)) {
        nir_opt_copy_prop(nir);
        nir_opt_constant_folding(nir);
        nir_opt_algebraic(nir);
        nir_opt_dce(nir);
        nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    }
}

bool has_illegal_8bit_or_unaligned_ssbo(const nir_shader *nir, std::string &detail) {
    nir_foreach_function_impl (impl, nir) {
        nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic == nir_intrinsic_load_ssbo) {
                    const uint32_t bs = intr->def.bit_size;
                    const uint32_t bytes = intr->def.num_components * (bs / 8u);
                    const uint32_t al = nir_intrinsic_align(intr);
                    if (bs < 16u || (bytes & 1u) != 0u || al < 2u) {
                        detail = "internal compiler error: illegal sub-16-bit or align-1 load_ssbo survived lowering (bs=" +
                                 std::to_string(bs) + ", bytes=" + std::to_string(bytes) +
                                 ", align=" + std::to_string(al) + ")";
                        return true;
                    }
                } else if (intr->intrinsic == nir_intrinsic_store_ssbo) {
                    const uint32_t bs = intr->src[0].ssa->bit_size;
                    const uint32_t bytes = intr->num_components * (bs / 8u);
                    const uint32_t al = nir_intrinsic_align(intr);
                    if (bs < 16u || (bytes & 1u) != 0u || al < 2u) {
                        detail = "internal compiler error: illegal sub-16-bit or align-1 store_ssbo survived lowering (bs=" +
                                 std::to_string(bs) + ", bytes=" + std::to_string(bytes) +
                                 ", align=" + std::to_string(al) + ")";
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

// Metal (MSL / AIR) allows divergent indexing into bindless texture/sampler/image/buffer arrays
// without an explicit NonUniform annotation (unlike SPIR-V). Mesa ir3 only emits the hardware
// `.nonuniform` flag (IR3_INSTR_NONUNIF) when `tex->texture_non_uniform`, `tex->sampler_non_uniform`,
// or `ACCESS_NON_UNIFORM` is set in NIR. Without it, Adreno A7xx executes `.uniform.base2`
// fetches using a single lane's descriptor index (including stale GPR contents from inactive lanes
// inside divergent control flow), causing out-of-bounds descriptor table reads / SMMU faults.
void mark_nonuniform_bindless_accesses(nir_shader *nir) {
    for (int iter = 0; iter < 4; ++iter) {
        nir_divergence_analysis(nir);
        bool changed = false;

        nir_foreach_function_impl (impl, nir) {
            nir_foreach_block (block, impl) {
                nir_foreach_instr (instr, block) {
                    if (instr->type == nir_instr_type_tex) {
                        nir_tex_instr *tex = nir_instr_as_tex(instr);
                        for (unsigned i = 0; i < tex->num_srcs; ++i) {
                            const nir_tex_src &s = tex->src[i];
                            if (!s.src.ssa || !s.src.ssa->divergent) continue;
                            if ((s.src_type == nir_tex_src_texture_handle ||
                                 s.src_type == nir_tex_src_texture_2_handle ||
                                 s.src_type == nir_tex_src_texture_offset) &&
                                !tex->texture_non_uniform) {
                                tex->texture_non_uniform = true;
                                changed = true;
                            } else if ((s.src_type == nir_tex_src_sampler_handle ||
                                        s.src_type == nir_tex_src_sampler_2_handle ||
                                        s.src_type == nir_tex_src_sampler_offset) &&
                                       !tex->sampler_non_uniform) {
                                tex->sampler_non_uniform = true;
                                changed = true;
                            }
                        }
                    } else if (instr->type == nir_instr_type_intrinsic) {
                        nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                        if (!nir_intrinsic_has_access(intr)) continue;
                        const unsigned acc = static_cast<unsigned>(nir_intrinsic_access(intr));
                        if (acc & ACCESS_NON_UNIFORM) continue;

                        int rsrc_src = -1;
                        switch (intr->intrinsic) {
                            case nir_intrinsic_store_ssbo:
                                rsrc_src = 1;
                                break;
                            case nir_intrinsic_load_ubo:
                            case nir_intrinsic_load_ubo_vec4:
                            case nir_intrinsic_load_ssbo:
                            case nir_intrinsic_load_ssbo_ir3:
                            case nir_intrinsic_ssbo_atomic:
                            case nir_intrinsic_ssbo_atomic_swap:
                            case nir_intrinsic_get_ssbo_size:
                            case nir_intrinsic_bindless_image_load:
                            case nir_intrinsic_bindless_image_store:
                            case nir_intrinsic_bindless_image_atomic:
                            case nir_intrinsic_bindless_image_atomic_swap:
                            case nir_intrinsic_bindless_image_size:
                            case nir_intrinsic_bindless_image_samples:
                            case nir_intrinsic_bindless_image_samples_identical:
                            case nir_intrinsic_bindless_image_texel_address:
                                rsrc_src = 0;
                                break;
                            default:
                                break;
                        }
                        if (rsrc_src >= 0 && intr->src[rsrc_src].ssa &&
                            intr->src[rsrc_src].ssa->divergent) {
                            nir_intrinsic_set_access(
                                intr,
                                static_cast<enum gl_access_qualifier>(acc | ACCESS_NON_UNIFORM));
                            changed = true;
                        }
                    }
                }
            }
        }
        if (!changed) break;
    }
}


// Gen8 (Adreno 830, 0x44050001) pre-finalize NIR errata pass:
// 1. Widen any remaining 16-bit derivative intrinsics (ddx/ddy*) to fp32.
// 2. Sanitize GLSL_SAMPLER_DIM_CUBE texture coords against NaN/Inf/all-zero major-axis vectors.
void lower_gen8_nir_errata(nir_shader *nir) {
    bool progress = false;
    nir_foreach_function_impl (impl, nir) {
        bool impl_progress = false;
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type == nir_instr_type_intrinsic) {
                    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                    switch (intr->intrinsic) {
                        case nir_intrinsic_ddx:
                        case nir_intrinsic_ddx_coarse:
                        case nir_intrinsic_ddx_fine:
                        case nir_intrinsic_ddy:
                        case nir_intrinsic_ddy_coarse:
                        case nir_intrinsic_ddy_fine: {
                            nir_def *src0 = intr->src[0].ssa;
                            if (src0 && (intr->def.bit_size == 16 || src0->bit_size == 16)) {
                                b.cursor = nir_before_instr(instr);
                                nir_def *src32 = (src0->bit_size == 16) ? nir_f2f32(&b, src0) : src0;
                                nir_def *d32 = nir_build_deriv(&b, src32, intr->intrinsic);
                                nir_def *out = (intr->def.bit_size == 16) ? nir_f2f16(&b, d32) : d32;
                                nir_def_rewrite_uses(&intr->def, out);
                                nir_instr_remove(instr);
                                impl_progress = true;
                            }
                            break;
                        }
                        default:
                            break;
                    }
                } else if (instr->type == nir_instr_type_tex) {
                    nir_tex_instr *tex = nir_instr_as_tex(instr);
                    if (tex->sampler_dim != GLSL_SAMPLER_DIM_CUBE || nir_tex_instr_is_query(tex)) {
                        continue;
                    }
                    const int coord_idx = nir_tex_instr_src_index(tex, nir_tex_src_coord);
                    if (coord_idx < 0 || !tex->src[coord_idx].src.ssa) continue;
                    nir_def *coord = tex->src[coord_idx].src.ssa;
                    if (coord->num_components < 3 ||
                        (coord->bit_size != 16 && coord->bit_size != 32)) {
                        continue;
                    }
                    b.cursor = nir_before_instr(instr);
                    const unsigned bs = coord->bit_size;
                    nir_def *zero = nir_imm_floatN_t(&b, 0.0, bs);
                    nir_def *one = nir_imm_floatN_t(&b, 1.0, bs);
                    nir_def *eps = nir_imm_floatN_t(&b, 1.0e-30, bs);
                    nir_def *cx = nir_channel(&b, coord, 0);
                    nir_def *cy = nir_channel(&b, coord, 1);
                    nir_def *cz = nir_channel(&b, coord, 2);
                    // c - c == 0 holds iff c is finite (neither NaN nor +/-Inf).
                    nir_def *fin_x = nir_feq(&b, nir_fsub(&b, cx, cx), zero);
                    nir_def *fin_y = nir_feq(&b, nir_fsub(&b, cy, cy), zero);
                    nir_def *fin_z = nir_feq(&b, nir_fsub(&b, cz, cz), zero);
                    nir_def *all_fin = nir_iand(&b, nir_iand(&b, fin_x, fin_y), fin_z);
                    nir_def *max_abs = nir_fmax(&b, nir_fmax(&b, nir_fabs(&b, cx), nir_fabs(&b, cy)),
                                                nir_fabs(&b, cz));
                    nir_def *non_zero = nir_flt(&b, eps, max_abs);
                    nir_def *valid = nir_iand(&b, all_fin, non_zero);
                    nir_def *comps[NIR_MAX_VEC_COMPONENTS]{};
                    comps[0] = nir_bcsel(&b, valid, cx, zero);
                    comps[1] = nir_bcsel(&b, valid, cy, zero);
                    comps[2] = nir_bcsel(&b, valid, cz, one);
                    for (unsigned c = 3; c < coord->num_components; ++c) {
                        comps[c] = nir_channel(&b, coord, c);
                    }
                    nir_def *san = nir_vec(&b, comps, coord->num_components);
                    nir_src_rewrite(&tex->src[coord_idx].src, san);
                    impl_progress = true;
                }
            }
        }
        if (impl_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            progress = true;
        }
    }
    if (progress) {
        nir_opt_constant_folding(nir);
        nir_opt_dce(nir);
    }
}

// Detect Adreno cat1 relative GPR mov (`mov-relgpr`: `r<a0.x+k>` src or DST_REL dst) in
// encoded 64-bit IR3 machine code (exact bit layout from Mesa ir3-cat1.xml:125-400).
bool ir3_bin_uses_relgpr_a0(const uint32_t *bin, uint32_t sizedwords) {
    if (!bin || sizedwords < 2u) return false;
    const uint32_t n_insns = sizedwords / 2u;
    for (uint32_t i = 0u; i < n_insns; ++i) {
        const uint64_t w = static_cast<uint64_t>(bin[i * 2u]) |
                           (static_cast<uint64_t>(bin[i * 2u + 1u]) << 32u);
        if (((w >> 61u) & 7u) != 1u) continue; // cat1 only
        if (((w >> 57u) & 3u) != 0u) continue; // mov/cov/mova only
        // mov-relgpr: bits[54:53]==00, bit 11==1, bit 10==0, bits[31:12]==0
        if (((w >> 53u) & 3u) == 0u && ((w >> 10u) & 0x3FFFFFu) == 2u) return true;
        // DST_REL (bit 49): relative dest r<a0.x+k>
        if (((w >> 49u) & 1u) != 0u) return true;
    }
    return false;
}

static nir_alu_type infer_ssa_base_type(nir_def *v, nir_def *consumer_def, int depth = 0) {
    nir_instr *pi = v ? nir_def_instr(v) : nullptr;
    if (pi && depth < 3) {
        switch (pi->type) {
            case nir_instr_type_alu: {
                nir_alu_instr *alu = nir_instr_as_alu(pi);
                if (alu->op == nir_op_mov || alu->op == nir_op_vec2 ||
                    alu->op == nir_op_vec3 || alu->op == nir_op_vec4) {
                    return infer_ssa_base_type(alu->src[0].src.ssa, consumer_def, depth + 1);
                }
                if (alu->op == nir_op_bcsel || alu->op == nir_op_icsel_eqz) {
                    return infer_ssa_base_type(alu->src[1].src.ssa, consumer_def, depth + 1);
                }
                nir_alu_type bt = nir_alu_type_get_base_type(nir_op_infos[alu->op].output_type);
                if (bt == nir_type_float || bt == nir_type_int || bt == nir_type_uint) return bt;
                break;
            }
            case nir_instr_type_tex:
                return nir_alu_type_get_base_type(nir_instr_as_tex(pi)->dest_type);
            case nir_instr_type_intrinsic: {
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(pi);
                if (nir_intrinsic_has_dest_type(intr))
                    return nir_alu_type_get_base_type(nir_intrinsic_dest_type(intr));
                if (intr->intrinsic == nir_intrinsic_load_frag_coord ||
                    intr->intrinsic == nir_intrinsic_load_interpolated_input)
                    return nir_type_float;
                break;
            }
            default: break;
        }
    }
    nir_def *probe = consumer_def ? consumer_def : v;
    if (probe) {
        nir_foreach_use (use_src, probe) {
            nir_instr *ui = nir_src_use_instr(use_src);
            if (ui && ui->type == nir_instr_type_alu) {
                nir_alu_instr *ualu = nir_instr_as_alu(ui);
                for (unsigned i = 0; i < nir_op_infos[ualu->op].num_inputs; ++i) {
                    if (ualu->src[i].src.ssa == probe) {
                        nir_alu_type bt = nir_alu_type_get_base_type(nir_op_infos[ualu->op].input_types[i]);
                        if (bt == nir_type_float || bt == nir_type_int) return bt;
                    }
                }
            }
        }
    }
    return nir_type_uint;
}

static nir_def *coerce_bitsize_typed(nir_builder *b, nir_def *v, unsigned dst_bs,
                                     nir_def *consumer_def, mesa_shader_stage stage,
                                     const char *kind, nir_def *type_hint = nullptr) {
    const nir_alu_type bt = infer_ssa_base_type(type_hint ? type_hint : v, consumer_def);
    static std::atomic<uint32_t> s_log_cnt{0};
    const bool is_ptr64 = (v->bit_size == 64u || dst_bs == 64u);
    if (is_ptr64 || s_log_cnt.fetch_add(1u, std::memory_order_relaxed) < 32u) {
        fprintf(stderr, "[nmv2-ir3-fixup] stage=%d kind=%s %u->%u base=0x%x ptr64=%d\n",
                (int)stage, kind, v->bit_size, dst_bs, (unsigned)bt, (int)is_ptr64);
    }
    if (v->bit_size == 1u) return (bt == nir_type_float) ? nir_b2fN(b, v, dst_bs) : nir_b2iN(b, v, dst_bs);
    if (dst_bs == 1u)      return (bt == nir_type_float) ? nir_fneu_imm(b, v, 0.0) : nir_ine_imm(b, v, 0);
    if (bt == nir_type_float && v->bit_size >= 16u && dst_bs >= 16u) return nir_f2fN(b, v, dst_bs);
    if (bt == nir_type_int) return nir_i2iN(b, v, dst_bs);
    return nir_u2uN(b, v, dst_bs);
}

void fixup_mismatched_phi_and_bcsel_bitsizes(nir_shader *nir) {
    nir_foreach_function_impl (impl, nir) {
        bool impl_progress = false;
        // Pass A: fix all nir_instr_type_phi sources
        nir_foreach_block (block, impl) {
            nir_foreach_phi (phi, block) {
                const unsigned dst_bs = phi->def.bit_size;
                nir_foreach_phi_src (psrc, phi) {
                    if (!psrc->src.ssa || psrc->src.ssa->bit_size == dst_bs) continue;
                    nir_builder b = nir_builder_create(impl);
                    b.cursor = nir_after_block_before_jump(psrc->pred);
                    nir_def *v = psrc->src.ssa;
                    nir_def *fixed = coerce_bitsize_typed(&b, v, dst_bs, &phi->def, nir->info.stage, "phi");
                    nir_src_rewrite(&psrc->src, fixed);
                    impl_progress = true;
                }
            }
        }
        // Pass B: fix all nir_op_bcsel / nir_op_icsel_eqz (fix3 logic preserved)
        nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
                if (instr->type != nir_instr_type_alu) continue;
                nir_alu_instr *alu = nir_instr_as_alu(instr);
                if (alu->op != nir_op_bcsel && alu->op != nir_op_icsel_eqz) continue;
                const unsigned dst_bs = alu->def.bit_size;
                for (unsigned i = 1; i <= 2; i++) {
                    if (nir_src_bit_size(alu->src[i].src) == dst_bs) continue;
                    nir_builder b = nir_builder_create(impl);
                    b.cursor = nir_before_instr(instr);
                    nir_def *orig_v = alu->src[i].src.ssa;
                    nir_def *v = nir_ssa_for_alu_src(&b, alu, i);
                    const char *kind = (alu->op == nir_op_icsel_eqz) ? "icsel_eqz" : "bcsel";
                    nir_def *fixed = coerce_bitsize_typed(&b, v, dst_bs, &alu->def, nir->info.stage, kind, orig_v);
                    nir_src_rewrite(&alu->src[i].src, fixed);
                    for (unsigned c = 0; c < alu->def.num_components; c++)
                        alu->src[i].swizzle[c] = static_cast<uint8_t>(c);
                    impl_progress = true;
                }
            }
        }
        if (impl_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
        }
    }
}

void finalize_and_fixup_ir3_shader(struct ir3_shader *s) {
    if (!s || !s->nir) return;
    if (!s->nir_finalized) {
        ir3_nir_post_finalize(s);
        s->nir_finalized = true;
    }
    fixup_mismatched_phi_and_bcsel_bitsizes(s->nir);
}

// Adreno A6xx/A7xx (< A8xx) hardware FP16 ALU strictly flushes subnormals to zero
// (shaderDenormFlushToZeroFloat16 = true, shaderDenormPreserveFloat16 = false),
// whereas Apple Silicon and Adreno Gen8+ preserve FP16 subnormals in hardware.
// Widen runtime 16-bit frcp/fdiv (and their bounded pure-FP arithmetic producer chains and
// immediate fmul/ffma/fsat consumers) to FP32 when FTZ promotion is active while leaving
// constant-divisor folds (already turned into fmul by nir_opt_algebraic) in native FP16.
bool widen_fp16_div_for_ftz(nir_shader *nir) {
    if (!nir) return false;
    const char *no_env = std::getenv("NM_AIR_NO_WIDEN_F16_DIV");
    if (no_env && no_env[0] != '\0' && no_env[0] != '0') return false;

    auto swiz_def = [](nir_builder *b, nir_def *v, const nir_alu_src &src, unsigned ncomp) -> nir_def * {
        bool identity = (v->num_components == ncomp);
        for (unsigned i = 0u; identity && i < ncomp; ++i) {
            if (src.swizzle[i] != i) identity = false;
        }
        if (identity) return v;
        unsigned sw[NIR_MAX_VEC_COMPONENTS]{};
        for (unsigned i = 0u; i < ncomp; ++i) sw[i] = src.swizzle[i];
        return nir_swizzle(b, v, sw, ncomp);
    };

    bool any_progress = false;
    nir_foreach_function_impl (impl, nir) {
        nir_builder b = nir_builder_create(impl);
        std::unordered_map<nir_def *, nir_def *> rcp_f32_map;
        std::unordered_map<nir_def *, nir_def *> narrowed_f32_map;
        bool impl_progress = false;

        nir_foreach_block (blk, impl) {
            std::unordered_map<nir_def *, nir_def *> blk_cache;

            std::function<nir_def *(nir_def *, int, int &)> widen_def =
                [&](nir_def *def, int depth, int &budget) -> nir_def * {
                if (def->bit_size == 32u) return def;
                if (def->bit_size != 16u || def->num_components > 4u) return nir_f2f32(&b, def);
                if (auto it = rcp_f32_map.find(def); it != rcp_f32_map.end()) return it->second;
                if (auto it = narrowed_f32_map.find(def); it != narrowed_f32_map.end()) return it->second;
                if (auto it = blk_cache.find(def); it != blk_cache.end()) return it->second;

                nir_instr *def_ins = nir_def_instr(def);
                if (def_ins && def_ins->type == nir_instr_type_load_const) {
                    const nir_load_const_instr *lc = nir_instr_as_load_const(def_ins);
                    nir_const_value vals[4]{};
                    for (unsigned i = 0u; i < def->num_components; ++i) {
                        vals[i].f32 = _mesa_half_to_float(lc->value[i].u16);
                    }
                    const uint32_t saved = b.fp_math_ctrl;
                    b.fp_math_ctrl = nir_fp_fast_math;
                    nir_def *r = nir_build_imm(&b, def->num_components, 32u, vals);
                    b.fp_math_ctrl = saved;
                    blk_cache[def] = r;
                    return r;
                }

                if (depth > 0 && budget > 0 && def_ins && def_ins->type == nir_instr_type_alu) {
                    const nir_alu_instr *a = nir_instr_as_alu(def_ins);
                    const unsigned nc = a->def.num_components;
                    if (a->op == nir_op_f2f16 || a->op == nir_op_f2f16_rtne || a->op == nir_op_f2f16_rtz) {
                        if (a->src[0].src.ssa->bit_size == 32u) {
                            const uint32_t saved = b.fp_math_ctrl;
                            b.fp_math_ctrl = nir_fp_fast_math;
                            nir_def *r = swiz_def(&b, a->src[0].src.ssa, a->src[0], nc);
                            b.fp_math_ctrl = saved;
                            blk_cache[def] = r;
                            return r;
                        }
                    }

                    auto wsrc = [&](unsigned idx) -> nir_def * {
                        const unsigned sc = nir_ssa_alu_instr_src_components(a, idx);
                        nir_def *wd = widen_def(a->src[idx].src.ssa, depth - 1, budget);
                        return swiz_def(&b, wd, a->src[idx], sc);
                    };

                    const bool is_bcsel_bool =
                        (a->op == nir_op_bcsel && a->src[0].src.ssa->bit_size == 1u);
                    bool supported = is_bcsel_bool;
                    switch (a->op) {
                        case nir_op_mov:
                        case nir_op_fneg:
                        case nir_op_fabs:
                        case nir_op_fsat:
                        case nir_op_fsqrt:
                        case nir_op_frcp:
                        case nir_op_fadd:
                        case nir_op_fsub:
                        case nir_op_fmul:
                        case nir_op_fdiv:
                        case nir_op_fmin:
                        case nir_op_fmax:
                        case nir_op_ffma:
                        case nir_op_fdot2:
                        case nir_op_fdot3:
                        case nir_op_fdot4:
                        case nir_op_vec2:
                        case nir_op_vec3:
                        case nir_op_vec4:
                            supported = true;
                            break;
                        default:
                            break;
                    }

                    if (supported) {
                        --budget;
                        const uint32_t saved = b.fp_math_ctrl;
                        nir_def *r = nullptr;
                        if (is_bcsel_bool) {
                            const unsigned sc0 = nir_ssa_alu_instr_src_components(a, 0u);
                            nir_def *c = swiz_def(&b, a->src[0].src.ssa, a->src[0], sc0);
                            nir_def *t = wsrc(1u);
                            nir_def *f = wsrc(2u);
                            b.fp_math_ctrl = nir_fp_fast_math;
                            r = nir_bcsel(&b, c, t, f);
                        } else if (a->op == nir_op_vec2 || a->op == nir_op_vec3 || a->op == nir_op_vec4) {
                            nir_def *elems[4]{};
                            for (unsigned i = 0u; i < nc; ++i) elems[i] = wsrc(i);
                            b.fp_math_ctrl = nir_fp_fast_math;
                            r = nir_vec(&b, elems, nc);
                        } else if (a->op == nir_op_mov) {
                            b.fp_math_ctrl = nir_fp_fast_math;
                            r = wsrc(0u);
                        } else {
                            nir_def *s0 = wsrc(0u);
                            nir_def *s1 = (nir_op_infos[a->op].num_inputs >= 2u) ? wsrc(1u) : nullptr;
                            nir_def *s2 = (nir_op_infos[a->op].num_inputs >= 3u) ? wsrc(2u) : nullptr;
                            b.fp_math_ctrl = nir_op_valid_fp_math_ctrl(a->op, a->fp_math_ctrl);
                            switch (a->op) {
                                case nir_op_fneg:  r = nir_fneg(&b, s0); break;
                                case nir_op_fabs:  r = nir_fabs(&b, s0); break;
                                case nir_op_fsat:  r = nir_fsat(&b, s0); break;
                                case nir_op_fsqrt: r = nir_fsqrt(&b, s0); break;
                                case nir_op_frcp:  r = nir_frcp(&b, s0); break;
                                case nir_op_fadd:  r = nir_fadd(&b, s0, s1); break;
                                case nir_op_fsub:  r = nir_fsub(&b, s0, s1); break;
                                case nir_op_fmul:  r = nir_fmul(&b, s0, s1); break;
                                case nir_op_fdiv:  r = nir_fdiv(&b, s0, s1); break;
                                case nir_op_fmin:  r = nir_fmin(&b, s0, s1); break;
                                case nir_op_fmax:  r = nir_fmax(&b, s0, s1); break;
                                case nir_op_ffma:  r = nir_ffma(&b, s0, s1, s2); break;
                                case nir_op_fdot2:
                                case nir_op_fdot3:
                                case nir_op_fdot4: r = nir_fdot(&b, s0, s1); break;
                                default: break;
                            }
                        }
                        b.fp_math_ctrl = saved;
                        if (r) {
                            blk_cache[def] = r;
                            return r;
                        }
                    }
                }

                const uint32_t saved = b.fp_math_ctrl;
                b.fp_math_ctrl = nir_fp_fast_math;
                nir_def *r = nir_f2f32(&b, def);
                b.fp_math_ctrl = saved;
                blk_cache[def] = r;
                return r;
            };

            nir_foreach_instr_safe (instr, blk) {
                if (instr->type != nir_instr_type_alu) continue;
                nir_alu_instr *alu = nir_instr_as_alu(instr);
                if (alu->def.bit_size != 16u || alu->def.num_components > 4u) continue;
                const unsigned nc = alu->def.num_components;
                b.cursor = nir_before_instr(instr);
                int budget = 32;

                auto widen_src = [&](unsigned idx) -> nir_def * {
                    const unsigned sc = nir_ssa_alu_instr_src_components(alu, idx);
                    nir_def *wd = widen_def(alu->src[idx].src.ssa, 5, budget);
                    return swiz_def(&b, wd, alu->src[idx], sc);
                };

                if (alu->op == nir_op_frcp) {
                    nir_def *d32 = widen_src(0u);
                    b.fp_math_ctrl = nir_op_valid_fp_math_ctrl(nir_op_frcp, alu->fp_math_ctrl);
                    nir_def *inv32 = nir_frcp(&b, d32);
                    b.fp_math_ctrl = nir_fp_fast_math;
                    nir_def *inv16 = nir_f2f16(&b, inv32);
                    nir_def_replace(&alu->def, inv16);
                    rcp_f32_map[inv16] = inv32;
                    blk_cache[inv16] = inv32;
                    impl_progress = true;
                } else if (alu->op == nir_op_fdiv) {
                    nir_def *s0 = widen_src(0u);
                    nir_def *s1 = widen_src(1u);
                    b.fp_math_ctrl = nir_op_valid_fp_math_ctrl(nir_op_fdiv, alu->fp_math_ctrl);
                    nir_def *r32 = nir_fdiv(&b, s0, s1);
                    b.fp_math_ctrl = nir_fp_fast_math;
                    nir_def *r16 = nir_f2f16(&b, r32);
                    nir_def_replace(&alu->def, r16);
                    narrowed_f32_map[r16] = r32;
                    blk_cache[r16] = r32;
                    impl_progress = true;
                } else if (alu->op == nir_op_fmul &&
                           (rcp_f32_map.count(alu->src[0].src.ssa) ||
                            rcp_f32_map.count(alu->src[1].src.ssa))) {
                    nir_def *s0 = widen_src(0u);
                    nir_def *s1 = widen_src(1u);
                    b.fp_math_ctrl = nir_op_valid_fp_math_ctrl(nir_op_fmul, alu->fp_math_ctrl);
                    nir_def *r32 = nir_fmul(&b, s0, s1);
                    b.fp_math_ctrl = nir_fp_fast_math;
                    nir_def *r16 = nir_f2f16(&b, r32);
                    nir_def_replace(&alu->def, r16);
                    narrowed_f32_map[r16] = r32;
                    blk_cache[r16] = r32;
                    impl_progress = true;
                } else if (alu->op == nir_op_ffma &&
                           (rcp_f32_map.count(alu->src[0].src.ssa) ||
                            rcp_f32_map.count(alu->src[1].src.ssa))) {
                    nir_def *s0 = widen_src(0u);
                    nir_def *s1 = widen_src(1u);
                    nir_def *s2 = widen_src(2u);
                    b.fp_math_ctrl = nir_op_valid_fp_math_ctrl(nir_op_ffma, alu->fp_math_ctrl);
                    nir_def *r32 = nir_ffma(&b, s0, s1, s2);
                    b.fp_math_ctrl = nir_fp_fast_math;
                    nir_def *r16 = nir_f2f16(&b, r32);
                    nir_def_replace(&alu->def, r16);
                    narrowed_f32_map[r16] = r32;
                    blk_cache[r16] = r32;
                    impl_progress = true;
                } else if (alu->op == nir_op_fsat &&
                           (narrowed_f32_map.count(alu->src[0].src.ssa) ||
                            rcp_f32_map.count(alu->src[0].src.ssa))) {
                    auto it = narrowed_f32_map.find(alu->src[0].src.ssa);
                    nir_def *src32 = (it != narrowed_f32_map.end())
                                         ? it->second
                                         : rcp_f32_map.at(alu->src[0].src.ssa);
                    nir_def *s0 = swiz_def(&b, src32, alu->src[0], nc);
                    b.fp_math_ctrl = nir_op_valid_fp_math_ctrl(nir_op_fsat, alu->fp_math_ctrl);
                    nir_def *r32 = nir_fsat(&b, s0);
                    b.fp_math_ctrl = nir_fp_fast_math;
                    nir_def *r16 = nir_f2f16(&b, r32);
                    nir_def_replace(&alu->def, r16);
                    narrowed_f32_map[r16] = r32;
                    blk_cache[r16] = r32;
                    impl_progress = true;
                }
            }
        }

        if (impl_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            any_progress = true;
        }
    }

    if (any_progress) {
        nir->info.bit_sizes_float |= 32u;
        nir_opt_copy_prop(nir);
        nir_opt_dce(nir);
    }
    return any_progress;
}

// v440: Promote FP16 ALU chains seeded by subnormal or near-subnormal FP16 float constants
// (0 < |c| < 2^-11 ~= 4.88e-4, raw magnitude < 0x1000) to FP32 on FTZ targets (< A8XX or forced).
// Prevents WeatherUI `droplets_fragment` (`(r + 0.08h) * 0.0001h`) and VFX `particle_quad_frag`
// (`fmax(alpha, 0xH0100)`) from flushing subnormal denominators to +0.0.
bool promote_fp16_subnormal_chains(nir_shader *nir) {
    static const bool s_disable = []() {
        const char *e = std::getenv("NM_AIR_NO_FP16_SUBNORMAL_PROMOTE");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    if (s_disable || !nir) return false;
    static const bool s_log = []() {
        const char *e = std::getenv("NATIVE_METAL_LOG_LICM");
        return e && e[0] != '\0' && e[0] != '0';
    }();

    auto is_fp16_alu_op = [](nir_op op) -> bool {
        switch (op) {
        case nir_op_mov:
        case nir_op_vec2:
        case nir_op_vec3:
        case nir_op_vec4:
        case nir_op_bcsel:
        case nir_op_fneg:
        case nir_op_fabs:
        case nir_op_fadd:
        case nir_op_fsub:
        case nir_op_fmul:
        case nir_op_ffma:
        case nir_op_fdiv:
        case nir_op_frcp:
        case nir_op_fsqrt:
        case nir_op_frsq:
        case nir_op_fmin:
        case nir_op_fmax:
        case nir_op_fsat:
            return true;
        default:
            return false;
        }
    };
    auto is_fp16_cmp_op = [](nir_op op) -> bool {
        switch (op) {
        case nir_op_flt:
        case nir_op_fge:
        case nir_op_feq:
        case nir_op_fneu:
            return true;
        default:
            return false;
        }
    };
    auto is_passthrough_op = [](nir_op op) -> bool {
        return op == nir_op_mov || op == nir_op_vec2 || op == nir_op_vec3 ||
               op == nir_op_vec4 || op == nir_op_bcsel;
    };
    auto reaches_float_use = [&](auto &&self, nir_def *def,
                                 std::unordered_set<nir_def *> &vis, int depth) -> bool {
        if (!def || depth > 8 || !vis.insert(def).second) return false;
        nir_foreach_use (use, def) {
            nir_instr *ins = nir_src_use_instr(use);
            if (!ins) continue;
            if (ins->type == nir_instr_type_alu) {
                nir_alu_instr *alu = nir_instr_as_alu(ins);
                if (alu->op >= nir_num_opcodes) continue;
                const nir_op_info &info = nir_op_infos[alu->op];
                for (unsigned i = 0; i < info.num_inputs; ++i) {
                    if (&alu->src[i].src != use) continue;
                    if (alu->op == nir_op_bcsel && i == 0u) continue;
                    if (nir_alu_type_get_base_type(info.input_types[i]) == nir_type_float) {
                        return true;
                    }
                    if (is_passthrough_op(alu->op) && alu->def.bit_size == 16u) {
                        if (self(self, &alu->def, vis, depth + 1)) return true;
                    }
                }
            } else if (ins->type == nir_instr_type_phi) {
                nir_phi_instr *phi = nir_instr_as_phi(ins);
                if (phi->def.bit_size == 16u && self(self, &phi->def, vis, depth + 1)) {
                    return true;
                }
            }
        }
        return false;
    };
    auto is_upper_clamp_fmin = [](nir_alu_instr *alu) -> bool {
        if (alu->op != nir_op_fmin) return false;
        for (unsigned i = 0; i < 2u; ++i) {
            nir_instr *sins = nir_def_instr(alu->src[i].src.ssa);
            if (!sins || sins->type != nir_instr_type_load_const) continue;
            nir_load_const_instr *lc = nir_instr_as_load_const(sins);
            if (lc->def.bit_size != 16u) continue;
            bool all_ge_half = true;
            for (unsigned c = 0; c < alu->def.num_components; ++c) {
                const uint8_t sw = alu->src[i].swizzle[c];
                const float fv = _mesa_half_to_float(lc->value[sw].u16);
                if (!(fv >= 0.5f)) {
                    all_ge_half = false;
                    break;
                }
            }
            if (all_ge_half) return true;
        }
        return false;
    };

    bool any_progress = false;
    uint32_t total_promoted = 0u;

    nir_foreach_function_impl (impl, nir) {
        std::unordered_set<nir_def *> promoted;
        std::vector<nir_def *> worklist;

        nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
                if (instr->type != nir_instr_type_load_const) continue;
                nir_load_const_instr *lc = nir_instr_as_load_const(instr);
                if (lc->def.bit_size != 16u) continue;
                bool has_tiny = false;
                for (unsigned c = 0; c < lc->def.num_components; ++c) {
                    const uint16_t mag = lc->value[c].u16 & 0x7FFFu;
                    if (mag > 0u && mag < 0x1000u) {
                        has_tiny = true;
                        break;
                    }
                }
                if (!has_tiny) continue;
                std::unordered_set<nir_def *> vis;
                if (reaches_float_use(reaches_float_use, &lc->def, vis, 0)) {
                    if (promoted.insert(&lc->def).second) {
                        worklist.push_back(&lc->def);
                    }
                }
            }
        }
        if (worklist.empty()) continue;

        for (size_t wi = 0; wi < worklist.size(); ++wi) {
            nir_def *d = worklist[wi];
            nir_foreach_use (use, d) {
                nir_instr *ins = nir_src_use_instr(use);
                if (!ins) continue;
                if (ins->type == nir_instr_type_alu) {
                    nir_alu_instr *alu = nir_instr_as_alu(ins);
                    if (alu->def.bit_size != 16u || !is_fp16_alu_op(alu->op)) continue;
                    if (alu->op == nir_op_bcsel && &alu->src[0].src == use) continue;
                    if (is_passthrough_op(alu->op)) {
                        std::unordered_set<nir_def *> vis;
                        if (!reaches_float_use(reaches_float_use, &alu->def, vis, 0)) continue;
                    }
                    if (promoted.insert(&alu->def).second) {
                        if (alu->op != nir_op_fsat && !is_upper_clamp_fmin(alu)) {
                            worklist.push_back(&alu->def);
                        }
                    }
                } else if (ins->type == nir_instr_type_phi) {
                    nir_phi_instr *phi = nir_instr_as_phi(ins);
                    if (phi->def.bit_size != 16u) continue;
                    std::unordered_set<nir_def *> vis;
                    if (!reaches_float_use(reaches_float_use, &phi->def, vis, 0)) continue;
                    if (promoted.insert(&phi->def).second) {
                        worklist.push_back(&phi->def);
                    }
                }
            }
        }

        uint32_t non_const_cnt = 0u;
        for (nir_def *d : promoted) {
            if (nir_def_instr(d)->type != nir_instr_type_load_const) ++non_const_cnt;
        }
        if (non_const_cnt == 0u) continue;

        nir_builder b = nir_builder_create(impl);
        std::unordered_map<nir_def *, nir_def *> f32_map;
        std::vector<nir_phi_instr *> promoted_phis;

        auto convert_to_f32 = [&](nir_builder &cb, nir_def *src) -> nir_def * {
            auto it = f32_map.find(src);
            if (it != f32_map.end()) return it->second;
            nir_instr *sins = nir_def_instr(src);
            if (sins && sins->type == nir_instr_type_load_const) {
                nir_load_const_instr *lc = nir_instr_as_load_const(sins);
                nir_load_const_instr *nlc =
                    nir_load_const_instr_create(cb.shader, lc->def.num_components, 32u);
                for (unsigned c = 0; c < lc->def.num_components; ++c) {
                    nlc->value[c].f32 = _mesa_half_to_float(lc->value[c].u16);
                }
                nir_builder_instr_insert(&cb, &nlc->instr);
                return &nlc->def;
            }
            if (sins && sins->type == nir_instr_type_undef) {
                return nir_undef(&cb, src->num_components, 32u);
            }
            return nir_f2f32(&cb, src);
        };

        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type == nir_instr_type_phi) {
                    nir_phi_instr *phi = nir_instr_as_phi(instr);
                    if (!promoted.count(&phi->def)) continue;
                    nir_phi_instr *nphi = nir_phi_instr_create(nir);
                    nir_def_init(&nphi->instr, &nphi->def, phi->def.num_components, 32u);
                    f32_map[&phi->def] = &nphi->def;
                    promoted_phis.push_back(phi);
                } else if (instr->type == nir_instr_type_load_const) {
                    nir_load_const_instr *lc = nir_instr_as_load_const(instr);
                    if (!promoted.count(&lc->def)) continue;
                    b.cursor = nir_after_instr(&lc->instr);
                    nir_load_const_instr *nlc =
                        nir_load_const_instr_create(nir, lc->def.num_components, 32u);
                    for (unsigned c = 0; c < lc->def.num_components; ++c) {
                        nlc->value[c].f32 = _mesa_half_to_float(lc->value[c].u16);
                    }
                    nir_builder_instr_insert(&b, &nlc->instr);
                    f32_map[&lc->def] = &nlc->def;
                }
            }
        }

        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type != nir_instr_type_alu) continue;
                nir_alu_instr *alu = nir_instr_as_alu(instr);
                if (!promoted.count(&alu->def)) continue;
                b.cursor = nir_before_instr(&alu->instr);
                const unsigned nsrc = nir_op_infos[alu->op].num_inputs;
                nir_def *new_srcs[NIR_MAX_VEC_COMPONENTS]{};
                for (unsigned i = 0; i < nsrc; ++i) {
                    if (alu->op == nir_op_bcsel && i == 0u) {
                        new_srcs[i] = alu->src[i].src.ssa;
                    } else {
                        new_srcs[i] = convert_to_f32(b, alu->src[i].src.ssa);
                    }
                }
                nir_alu_instr *nalu = nir_alu_instr_create(nir, alu->op);
                nalu->fp_math_ctrl = alu->fp_math_ctrl;
                nir_def_init(&nalu->instr, &nalu->def, alu->def.num_components, 32u);
                for (unsigned i = 0; i < nsrc; ++i) {
                    nalu->src[i].src = nir_src_for_ssa(new_srcs[i]);
                    for (unsigned c = 0; c < NIR_MAX_VEC_COMPONENTS; ++c) {
                        nalu->src[i].swizzle[c] = alu->src[i].swizzle[c];
                    }
                }
                nir_builder_instr_insert(&b, &nalu->instr);
                f32_map[&alu->def] = &nalu->def;
            }
        }

        for (nir_phi_instr *phi : promoted_phis) {
            nir_phi_instr *nphi = nir_instr_as_phi(nir_def_instr(f32_map[&phi->def]));
            nir_foreach_phi_src (psrc, phi) {
                nir_def *sv = psrc->src.ssa;
                nir_def *f32v = nullptr;
                auto it = f32_map.find(sv);
                if (it != f32_map.end()) {
                    f32v = it->second;
                } else {
                    b.cursor = nir_after_block_before_jump(psrc->pred);
                    f32v = convert_to_f32(b, sv);
                }
                nir_phi_instr_add_src(nphi, psrc->pred, f32v);
            }
            nir_instr_insert_after(&phi->instr, &nphi->instr);
        }

        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type != nir_instr_type_alu) continue;
                nir_alu_instr *alu = nir_instr_as_alu(instr);
                if (promoted.count(&alu->def)) continue;
                if (alu->op == nir_op_f2f32 && alu->src[0].src.ssa->bit_size == 16u) {
                    auto it = f32_map.find(alu->src[0].src.ssa);
                    if (it != f32_map.end()) {
                        b.cursor = nir_before_instr(&alu->instr);
                        unsigned swiz[NIR_MAX_VEC_COMPONENTS]{};
                        for (unsigned c = 0; c < alu->def.num_components; ++c) {
                            swiz[c] = alu->src[0].swizzle[c];
                        }
                        nir_def *sw = nir_swizzle(&b, it->second, swiz, alu->def.num_components);
                        nir_def_replace(&alu->def, sw);
                    }
                } else if (is_fp16_cmp_op(alu->op) && alu->src[0].src.ssa->bit_size == 16u) {
                    if (f32_map.count(alu->src[0].src.ssa) || f32_map.count(alu->src[1].src.ssa)) {
                        b.cursor = nir_before_instr(&alu->instr);
                        nir_def *s0 = convert_to_f32(b, alu->src[0].src.ssa);
                        nir_def *s1 = convert_to_f32(b, alu->src[1].src.ssa);
                        nir_alu_instr *ncmp = nir_alu_instr_create(nir, alu->op);
                        ncmp->fp_math_ctrl = alu->fp_math_ctrl;
                        nir_def_init(&ncmp->instr, &ncmp->def, alu->def.num_components,
                                     alu->def.bit_size);
                        ncmp->src[0].src = nir_src_for_ssa(s0);
                        ncmp->src[1].src = nir_src_for_ssa(s1);
                        for (unsigned c = 0; c < NIR_MAX_VEC_COMPONENTS; ++c) {
                            ncmp->src[0].swizzle[c] = alu->src[0].swizzle[c];
                            ncmp->src[1].swizzle[c] = alu->src[1].swizzle[c];
                        }
                        nir_builder_instr_insert(&b, &ncmp->instr);
                        nir_def_replace(&alu->def, &ncmp->def);
                    }
                }
            }
        }

        for (nir_def *old_def : promoted) {
            nir_instr *oins = nir_def_instr(old_def);
            if (oins->type == nir_instr_type_load_const) continue;
            nir_def *f32_def = f32_map[old_def];
            nir_def *back = nullptr;
            auto get_back = [&]() -> nir_def * {
                if (!back) {
                    nir_instr *fins = nir_def_instr(f32_def);
                    b.cursor = (fins->type == nir_instr_type_phi)
                                   ? nir_after_phis(fins->block)
                                   : nir_after_instr(fins);
                    back = nir_f2f16(&b, f32_def);
                }
                return back;
            };
            nir_foreach_use_safe (use, old_def) {
                nir_instr *uins = nir_src_use_instr(use);
                if (!uins) continue;
                if (uins->type == nir_instr_type_alu &&
                    promoted.count(&nir_instr_as_alu(uins)->def)) {
                    continue;
                }
                if (uins->type == nir_instr_type_phi &&
                    promoted.count(&nir_instr_as_phi(uins)->def)) {
                    continue;
                }
                nir_src_rewrite(use, get_back());
            }
            nir_foreach_if_use_safe (use, old_def) {
                nir_src_rewrite(use, get_back());
            }
        }

        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type == nir_instr_type_alu &&
                    promoted.count(&nir_instr_as_alu(instr)->def)) {
                    nir_instr_remove(instr);
                } else if (instr->type == nir_instr_type_phi &&
                           promoted.count(&nir_instr_as_phi(instr)->def)) {
                    nir_instr_remove(instr);
                }
            }
        }

        total_promoted += non_const_cnt;
        nir_progress(true, impl, nir_metadata_control_flow);
        any_progress = true;
    }

    if (any_progress) {
        nir->info.bit_sizes_float |= 32u;
        nir_opt_constant_folding(nir);
        nir_opt_copy_prop(nir);
        nir_opt_dce(nir);
        if (s_log) {
            std::fprintf(stderr, "[NM-AIR] FP16-SUBNORMAL-PROMOTE stg=%u promoted=%u\n",
                         static_cast<unsigned>(nir->info.stage), total_promoted);
        }
    }
    return any_progress;
}
} // namespace
#endif

LoweringResult compile_air_entry_to_ir3(void *mesa_ir3_compiler,
                                        uint32_t chip_id,
                                        const AirModule &mod,
                                        const AirEntryPointMeta &entry,
                                        const LoweringOptions &opts,
                                        void *mesa_ir3_safe_compiler) {
    LoweringResult res;
#ifndef NM_AIR_HAS_MESA
    (void)mesa_ir3_compiler;
    (void)mesa_ir3_safe_compiler;
    (void)chip_id;
    (void)mod;
    (void)entry;
    (void)opts;
    res.status = NM_AIR_ERR_BACKEND_UNAVAILABLE;
    res.error_detail = "air-to-nir compiled without NM_AIR_HAS_MESA backend";
    return res;
#else
    auto *compiler = static_cast<struct ir3_compiler *>(mesa_ir3_compiler);
    auto *safe_compiler = static_cast<struct ir3_compiler *>(mesa_ir3_safe_compiler);
    if (!compiler) {
        res.status = NM_AIR_ERR_BACKEND_UNAVAILABLE;
        res.error_detail = "null Mesa ir3_compiler handle";
        return res;
    }

    NirBuildOutput built = lower_air_to_nir(compiler, mod, entry, opts);
    if (built.status != NM_AIR_OK || !built.nir) {
        res.status = built.status != NM_AIR_OK ? built.status : NM_AIR_ERR_NIR_LOWERING_FAILED;
        res.error_detail = built.error_detail;
        if (built.nir) ralloc_free(built.nir);
        return res;
    }

    nir_shader *nir = built.nir;
    res.meta = std::move(built.meta);

#ifndef NDEBUG
    nir_validate_shader(nir, "air-to-nir raw");
#endif
    std::string budget_err;
    bool used_shfl_deriv = false;
    if (!run_frontend_nir_passes(nir, budget_err, chip_id, &used_shfl_deriv)) {
        ralloc_free(nir);
        res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
        res.error_detail = std::move(budget_err);
        return res;
    }
    if (used_shfl_deriv) {
        res.meta.uses_subgroups = true;
    }
    if (compiler->gen >= 8) {
        if (nir->info.shared_size > 32768u) {
            ralloc_free(nir);
            res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
            res.error_detail = "Adreno 830 threadgroup shared memory exceeds 32768 bytes";
            return res;
        }
        lower_gen8_nir_errata(nir);
    }
    lower_ssbo_sub16_and_unaligned(nir);
    mark_nonuniform_bindless_accesses(nir);
    {
        static const bool s_force_fp16_ftz = []() {
            const char *e = std::getenv("NM_AIR_FORCE_FP16_FTZ_PROMOTE");
            return e && e[0] != '\0' && e[0] != '0';
        }();
        if (compiler->gen < 8u || s_force_fp16_ftz) {
            widen_fp16_div_for_ftz(nir);
            promote_fp16_subnormal_chains(nir);
        }
    }
#ifndef NDEBUG
    nir_validate_shader(nir, "air-to-nir post-frontend");
#endif

    struct ir3_shader_nir_options ir3_nir_opts{};
    fixup_mismatched_phi_and_bcsel_bitsizes(nir);
    ir3_finalize_nir(compiler, &ir3_nir_opts, nir);
    mark_nonuniform_bindless_accesses(nir);

    // Hard compile-time safety invariant (v9): ensure no 8-bit or align-1 SSBO intrinsic reaches
    // ir3_shader_from_nir / ir3_mem_access_size_align (which would emit ldib/stib.b.typed.1d.u16
    // expecting a dedicated FMT6_8_UINT descriptor that NativeMetal does not pack).
    std::string ssbo_err;
    if (has_illegal_8bit_or_unaligned_ssbo(nir, ssbo_err)) {
        ralloc_free(nir);
        res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
        res.error_detail = std::move(ssbo_err);
        return res;
    }

    // Hard compile-time safety invariant (R5): Adreno a6xx/a7xx ir3_a6xx.c:emit_atomic() only
    // supports integer atomic ops; float atomics (fadd/fmin/fmax) hit UNREACHABLE("boo").
    // Reject unsupported atomic ops cleanly before calling ir3_shader_from_nir().
    {
        bool unsupported_atomic = false;
        nir_atomic_op bad_op = nir_atomic_op_iadd;
        nir_foreach_function_impl(impl, nir) {
            nir_foreach_block(block, impl) {
                nir_foreach_instr(instr, block) {
                    if (instr->type != nir_instr_type_intrinsic) continue;
                    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                    switch (intr->intrinsic) {
                        case nir_intrinsic_ssbo_atomic:
                        case nir_intrinsic_ssbo_atomic_swap:
                        case nir_intrinsic_global_atomic:
                        case nir_intrinsic_global_atomic_swap:
                        case nir_intrinsic_image_atomic:
                        case nir_intrinsic_image_atomic_swap:
                        case nir_intrinsic_bindless_image_atomic:
                        case nir_intrinsic_bindless_image_atomic_swap:
                        case nir_intrinsic_shared_atomic:
                        case nir_intrinsic_shared_atomic_swap: {
                            const nir_atomic_op aop = nir_intrinsic_atomic_op(intr);
                            switch (aop) {
                                case nir_atomic_op_iadd:
                                case nir_atomic_op_imin:
                                case nir_atomic_op_umin:
                                case nir_atomic_op_imax:
                                case nir_atomic_op_umax:
                                case nir_atomic_op_iand:
                                case nir_atomic_op_ior:
                                case nir_atomic_op_ixor:
                                case nir_atomic_op_xchg:
                                case nir_atomic_op_cmpxchg:
                                    break;
                                default:
                                    unsupported_atomic = true;
                                    bad_op = aop;
                                    break;
                            }
                            break;
                        }
                        default:
                            break;
                    }
                    if (unsupported_atomic) break;
                }
                if (unsupported_atomic) break;
            }
            if (unsupported_atomic) break;
        }
        if (unsupported_atomic) {
            ralloc_free(nir);
            res.status = NM_AIR_ERR_UNSUPPORTED_INTRINSIC;
            res.error_detail = "unsupported Adreno atomic op=" + std::to_string(static_cast<unsigned>(bad_op));
            return res;
        }
    }

    // Hard compile-time memory safety guard (#387): bound live NIR blocks * SSA defs before
    // ir3_shader_from_nir -> ir3_ra -> ir3_spill::compute_next_distance() allocates
    // 2 * sizeof(unsigned) * block_count * definitions_count (~8B per pair).
    std::string spill_budget_err;
    const uint64_t post_limit = ir3_spill_matrix_limit_for_stage(
        nir->info.stage == MESA_SHADER_COMPUTE, true);
    if (exceeds_ir3_spill_matrix_budget(nir, post_limit, "post-finalize", spill_budget_err)) {
        ralloc_free(nir);
        res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
        res.error_detail = std::move(spill_budget_err);
        return res;
    }

    const bool nir_uses_fp16 = (nir->info.bit_sizes_float & 16u) != 0;

    if (opts.capture_nir) {
        res.nir_text = nir_to_string(nir);
    }

    struct ir3_shader_options sh_opts{};
    if (compiler->gen >= 8 || !compiler->info->props.supports_double_threadsize ||
        (entry.stage == AirStage::Fragment && res.meta.uses_subgroups)) {
        // Force single wavesize (64) on Gen8 / supports_double_threadsize=false (and FS subgroups)
        // so wave128 never corrupts subgroup reductions or spills.
        sh_opts.api_wavesize = IR3_SINGLE_ONLY;
        sh_opts.real_wavesize = IR3_SINGLE_ONLY;
    } else {
        sh_opts.api_wavesize = IR3_SINGLE_OR_DOUBLE;
        sh_opts.real_wavesize = IR3_SINGLE_OR_DOUBLE;
    }

    static const bool s_single_on_spill = []() {
        const char *e = std::getenv("NM_AIR_CS_SINGLE_ON_SPILL");
        return !e || !e[0] || e[0] != '0';
    }();
    static const bool s_log_fs_spill = []() {
        const char *e = std::getenv("NATIVE_METAL_LOG_FS_SPILL");
        return e && e[0] && e[0] != '0';
    }();
    const bool eligible_single_on_spill =
        s_single_on_spill &&
        (entry.stage == AirStage::Compute || entry.stage == AirStage::Fragment) &&
        sh_opts.real_wavesize == IR3_SINGLE_OR_DOUBLE;
    nir_shader *spill_retry_nir =
        eligible_single_on_spill ? nir_shader_clone(nullptr, nir) : nullptr;
    nir_shader *safe_delay_nir =
        (safe_compiler && safe_compiler != compiler && nir_uses_fp16)
            ? nir_shader_clone(nullptr, nir)
            : nullptr;

    // ir3_shader_from_nir takes ownership of `nir`!
    fixup_mismatched_phi_and_bcsel_bitsizes(nir);
    struct ir3_shader *shader = ir3_shader_from_nir(compiler, nir, &sh_opts);
    if (!shader) {
        ralloc_free(nir);
        if (spill_retry_nir) ralloc_free(spill_retry_nir);
        if (safe_delay_nir) ralloc_free(safe_delay_nir);
        res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
        res.error_detail = "ir3_shader_from_nir returned null";
        return res;
    }

    finalize_and_fixup_ir3_shader(shader);
    struct ir3_shader_key key{};
    struct ir3_shader_variant *v =
        ir3_shader_get_variant(shader, &key, false, opts.capture_disasm, nullptr, nullptr);
    if (!v || !v->bin || v->info.size == 0 || v->info.sizedwords == 0) {
        ir3_shader_destroy(shader);
        if (spill_retry_nir) ralloc_free(spill_retry_nir);
        if (safe_delay_nir) ralloc_free(safe_delay_nir);
        res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
        res.error_detail = "ir3_shader_get_variant failed to emit Adreno 740 IR3 binary";
        return res;
    }

    struct ir3_shader_options final_sh_opts = sh_opts;
    if (spill_retry_nir) {
        if (v->info.double_threadsize && v->pvtmem_size > 0u) {
            struct ir3_shader_options single_opts = sh_opts;
            single_opts.api_wavesize = IR3_SINGLE_ONLY;
            single_opts.real_wavesize = IR3_SINGLE_ONLY;
            struct ir3_shader *s2 = ir3_shader_from_nir(compiler, spill_retry_nir, &single_opts);
            spill_retry_nir = nullptr;
            if (s2) {
                finalize_and_fixup_ir3_shader(s2);
                struct ir3_shader_variant *v2 =
                    ir3_shader_get_variant(s2, &key, false, opts.capture_disasm, nullptr, nullptr);
                if (v2 && v2->bin && v2->info.size > 0 && v2->info.sizedwords > 0 &&
                    v2->pvtmem_size < v->pvtmem_size) {
                    if (s_log_fs_spill && entry.stage == AirStage::Fragment) {
                        std::fprintf(stderr,
                                     "[NM-AIR] FS-SINGLE-ON-SPILL fn=%s pvt=%u->%u regs=%d->%d instr=%u->%u\n",
                                     entry.func_name.c_str(), v->pvtmem_size, v2->pvtmem_size,
                                     v->info.max_reg + 1, v2->info.max_reg + 1,
                                     v->info.sizedwords / 2u, v2->info.sizedwords / 2u);
                    }
                    ir3_shader_destroy(shader);
                    shader = s2;
                    v = v2;
                    final_sh_opts = single_opts;
                } else {
                    ir3_shader_destroy(s2);
                }
            }
        } else {
            ralloc_free(spill_retry_nir);
            spill_retry_nir = nullptr;
        }
    }

    if (safe_delay_nir) {
        if ((v->info.max_half_reg >= 0 || nir_uses_fp16) &&
            ir3_bin_uses_relgpr_a0(v->bin, v->info.sizedwords)) {
            struct ir3_shader *s_safe = ir3_shader_from_nir(safe_compiler, safe_delay_nir, &final_sh_opts);
            safe_delay_nir = nullptr;
            if (s_safe) {
                finalize_and_fixup_ir3_shader(s_safe);
                struct ir3_shader_variant *v_safe =
                    ir3_shader_get_variant(s_safe, &key, false, opts.capture_disasm, nullptr, nullptr);
                if (v_safe && v_safe->bin && v_safe->info.size > 0 && v_safe->info.sizedwords > 0) {
                    ir3_shader_destroy(shader);
                    shader = s_safe;
                    v = v_safe;
                } else {
                    ir3_shader_destroy(s_safe);
                }
            }
        } else {
            ralloc_free(safe_delay_nir);
            safe_delay_nir = nullptr;
        }
    }

    if (compiler->gen >= 8) {
        if (v->constlen > 511u) {
            struct ir3_shader_key safe_key = key;
            safe_key.safe_constlen = true;
            struct ir3_shader_variant *v_cl =
                ir3_shader_get_variant(shader, &safe_key, false, opts.capture_disasm, nullptr, nullptr);
            if (v_cl && v_cl->bin && v_cl->info.size > 0 && v_cl->info.sizedwords > 0) {
                v = v_cl;
            }
        }
        if (v->info.double_threadsize || v->shared_size > 32768u || v->constlen > 511u) {
            const int dts = v->info.double_threadsize ? 1 : 0;
            const unsigned sh = v->shared_size;
            const unsigned cl = v->constlen;
            ir3_shader_destroy(shader);
            res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
            res.error_detail = "Adreno 830 variant violated Gen8 guard (dts=" +
                               std::to_string(dts) + " shared=" + std::to_string(sh) +
                               " constlen=" + std::to_string(cl) + ")";
            return res;
        }
    }

    /* fix12 Q4: removed stale compile-time [nmv2-ir3-err] PVT_MEM_BASE=0 warning banner
     * (PVT_MEM base/BO is bound later by cabi via refl.pvtmem_va; runtime pvtmem logic unchanged). */
    res.ir3_bytes.resize(v->info.size);
    std::memcpy(res.ir3_bytes.data(), v->bin, v->info.size);

    if (opts.capture_disasm && v->disasm_info.disasm) {
        res.disasm_text = v->disasm_info.disasm;
    }

    NmAirReflection &refl = res.reflection;
    std::memset(&refl, 0, sizeof(refl));
    refl.chip_id = chip_id;
    refl.stage = stage_to_cabi(entry.stage);
    refl.sizedwords = v->info.sizedwords;
    refl.binary_bytes = v->info.size;
    refl.constlen_vec4s = v->constlen;
    refl.instrlen_blocks = v->instrlen;
    refl.max_full_reg = v->info.max_reg;
    refl.max_half_reg = v->info.max_half_reg;
    refl.full_reg_footprint = (v->info.max_reg >= 0) ? static_cast<uint32_t>(v->info.max_reg + 1) : 0u;
    refl.half_reg_footprint = (v->info.max_half_reg >= 0) ? static_cast<uint32_t>(v->info.max_half_reg + 1) : 0u;
    refl.branchstack = ir3_shader_branchstack_hw(v);
    refl.shared_size_bytes = v->shared_size;
    refl.pvtmem_size_bytes = v->pvtmem_size;
    refl.subgroup_size = v->info.subgroup_size;
    refl.max_waves = v->info.max_waves;
    refl.local_size[0] = v->local_size[0] ? v->local_size[0] : res.meta.local_size[0];
    refl.local_size[1] = v->local_size[1] ? v->local_size[1] : res.meta.local_size[1];
    refl.local_size[2] = v->local_size[2] ? v->local_size[2] : res.meta.local_size[2];

    refl.total_in = v->total_in;
    refl.sysval_in = v->sysval_in;
    refl.varying_in = v->varying_in;
    refl.attr_in = v->attr_in;
    refl.num_uavs = v->num_uavs;
    refl.num_samp = (v->num_samp > 0) ? static_cast<uint32_t>(v->num_samp) : 0u;
    refl.fb_fetch_mask = res.meta.fb_fetch_mask;

    const bool has_kill = v->has_kill || res.meta.uses_discard;
    if (v->info.max_half_reg >= 0 || nir_uses_fp16) refl.flags |= NM_AIR_REFL_USES_FP16;
    if (res.meta.uses_bindless)    refl.flags |= NM_AIR_REFL_USES_BINDLESS;
    if (v->info.double_threadsize) refl.flags |= NM_AIR_REFL_DOUBLE_THREADSIZE;
    if (v->writes_pos)             refl.flags |= NM_AIR_REFL_WRITES_POSITION;
    if (has_kill)                  refl.flags |= (NM_AIR_REFL_USES_DISCARD | NM_AIR_REFL_HAS_KILL);
    if (v->early_preamble)         refl.flags |= NM_AIR_REFL_EARLY_PREAMBLE;
    if (res.meta.uses_subgroups)   refl.flags |= NM_AIR_REFL_USES_SUBGROUPS;
    if (v->shared_size > 0 || res.meta.uses_shared_mem) refl.flags |= NM_AIR_REFL_USES_SHARED_MEM;
    if (v->mergedregs)             refl.flags |= NM_AIR_REFL_MERGED_REGS;
    if (v->need_pixlod)                         refl.flags |= NM_AIR_REFL_NEED_PIXLOD;
    if (v->need_full_quad || used_shfl_deriv)   refl.flags |= NM_AIR_REFL_NEED_FULL_QUAD;
    if (v->no_earlyz)              refl.flags |= NM_AIR_REFL_NO_EARLYZ;
    if (v->sample_shading)         refl.flags |= NM_AIR_REFL_SAMPLE_SHADING;
    if (v->dual_src_blend)         refl.flags |= NM_AIR_REFL_DUAL_SRC_BLEND;
    if (v->writes_smask)           refl.flags |= NM_AIR_REFL_WRITES_SMASK;
    if (v->writes_psize)           refl.flags |= NM_AIR_REFL_WRITES_PSIZE;
    if (v->pvtmem_per_wave)        refl.flags |= NM_AIR_REFL_PVTMEM_PER_WAVE;
    if (v->frag_face)              refl.flags |= NM_AIR_REFL_FRAG_FACE;
    if (entry.stage == AirStage::Compute && (v->cs.force_linear_dispatch || res.meta.uses_subgroups)) refl.flags |= NM_AIR_REFL_CS_FORCE_LINEAR;
    if (entry.stage == AirStage::Compute && v->cs.round_robin_mode)      refl.flags |= NM_AIR_REFL_CS_ROUND_ROBIN;
    if (entry.stage == AirStage::Compute && v->has_barrier)              refl.flags |= NM_AIR_REFL_CS_HAS_BARRIER;

    sha256_bytes(res.ir3_bytes.data(), res.ir3_bytes.size(), refl.binary_sha256);

    // Initialize all hardware regids/locs to unused sentinels (0xFC for regids, 0xFF for VPC locs).
    constexpr uint32_t kInvalidReg = NM_AIR_INVALID_REGID;
    constexpr uint32_t kInvalidLoc = 0xFFu;
    refl.consts_ubo_idx = -1;
    refl.constant_data_offset = v->info.constant_data_offset;
    refl.constant_data_size = v->constant_data_size;

    refl.cs_local_id_regid = kInvalidReg;
    refl.cs_wgid_constid = kInvalidReg;
    refl.cs_wgsize_constid = kInvalidReg;
    refl.cs_num_workgroups_constid = kInvalidReg;

    refl.vs_vertex_id_regid = kInvalidReg;
    refl.vs_instance_id_regid = kInvalidReg;
    refl.vs_pos_regid = kInvalidReg;
    refl.vs_psize_regid = kInvalidReg;
    refl.vs_layer_regid = kInvalidReg;
    refl.vs_viewport_regid = kInvalidReg;
    refl.vs_driver_param_offset_vec4 = 0u;
    refl.vs_driver_param_dwords = 0u;
    refl.vs_clip_dist0_regid = kInvalidReg;
    refl.vs_clip_dist1_regid = kInvalidReg;
    refl.vs_clip_mask = 0u;

    refl.fs_face_regid = kInvalidReg;
    refl.fs_sample_id_regid = kInvalidReg;
    refl.fs_sample_mask_in_regid = kInvalidReg;
    refl.fs_coord_xy_regid = kInvalidReg;
    refl.fs_coord_zw_regid = kInvalidReg;
    for (int i = 0; i < 7; ++i) refl.fs_ij_regid[i] = kInvalidReg;
    refl.fs_depth_regid = kInvalidReg;
    refl.fs_smask_out_regid = kInvalidReg;
    refl.fs_stencilref_regid = kInvalidReg;
    for (int i = 0; i < 8; ++i) refl.fs_mrt_regid[i] = kInvalidReg;
    refl.fs_primid_loc = kInvalidLoc;
    refl.fs_viewid_loc = kInvalidLoc;

    const struct ir3_const_state *cs = ir3_const_state(v);
    if (cs) {
        refl.consts_ubo_idx = cs->consts_ubo.idx;
    }

    if (entry.stage == AirStage::Compute) {
        // On A740, ir3 allocates SYSTEM_VALUE_WORKGROUP_ID in shared reg r48.x (0xC0), NOT driver params!
        // Leave cs_wgid_constid = 0xFC when unused (Mesa tu_shader.cc:2227) — never overwrite with dp_base!
        refl.cs_local_id_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_LOCAL_INVOCATION_ID);
        refl.cs_wgid_constid = ir3_find_sysval_regid(v, SYSTEM_VALUE_WORKGROUP_ID);
        if (cs && cs->num_driver_params > 0) {
            const uint32_t dp_base = cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4 * 4u;
            refl.cs_wgsize_constid = dp_base + IR3_DP_CS(local_group_size_x);
            refl.cs_num_workgroups_constid = dp_base + IR3_DP_CS(num_work_groups_x);
        }
    } else if (entry.stage == AirStage::Vertex) {
        refl.vs_vertex_id_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_VERTEX_ID);
        refl.vs_instance_id_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_INSTANCE_ID);
        refl.vs_pos_regid = ir3_find_output_regid(v, VARYING_SLOT_POS);
        refl.vs_psize_regid = ir3_find_output_regid(v, VARYING_SLOT_PSIZ);
        refl.vs_layer_regid = ir3_find_output_regid(v, VARYING_SLOT_LAYER);
        refl.vs_viewport_regid = ir3_find_output_regid(v, VARYING_SLOT_VIEWPORT);
        refl.vs_clip_dist0_regid = ir3_find_output_regid(v, VARYING_SLOT_CLIP_DIST0);
        refl.vs_clip_dist1_regid = ir3_find_output_regid(v, VARYING_SLOT_CLIP_DIST1);
        uint32_t cmask = v->clip_mask;
        if (cmask == 0u) {
            if (VALIDREG(refl.vs_clip_dist0_regid)) {
                auto it = res.meta.output_compmask_by_slot.find(VARYING_SLOT_CLIP_DIST0);
                cmask |= (it != res.meta.output_compmask_by_slot.end() && it->second) ? (it->second & 0xFu) : 0xFu;
            }
            if (VALIDREG(refl.vs_clip_dist1_regid)) {
                auto it = res.meta.output_compmask_by_slot.find(VARYING_SLOT_CLIP_DIST1);
                cmask |= ((it != res.meta.output_compmask_by_slot.end() && it->second) ? (it->second & 0xFu) : 0xFu) << 4;
            }
        }
        refl.vs_clip_mask = cmask & 0xFFu;
        if (cs && cs->num_driver_params > 0 &&
            ir3_const_can_upload(&cs->allocs, IR3_CONST_ALLOC_DRIVER_PARAMS, v->constlen)) {
            refl.vs_driver_param_offset_vec4 = cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4;
            refl.vs_driver_param_dwords = cs->num_driver_params;
        }

        // Hard compile-time safety invariant (v8 / #403): on Adreno A6XX/A7XX, neither
        // VFD_DEST_CNTL_INSTR nor SP_VS_OUTPUT_REG has a HALF_PRECISION bit — both always read/write
        // 32-bit full registers (rN.c), and VPC interpolators are always 32-bit.
        for (unsigned i = 0; i < v->inputs_count; ++i) {
            if (!v->inputs[i].sysval && v->inputs[i].half) {
                ir3_shader_destroy(shader);
                res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
                res.error_detail = "internal compiler error: VS input allocated to 16-bit half register (VFD requires 32-bit full reg)";
                return res;
            }
        }
        for (unsigned i = 0; i < v->outputs_count; ++i) {
            if (v->outputs[i].half) {
                ir3_shader_destroy(shader);
                res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
                res.error_detail = "internal compiler error: VS output allocated to 16-bit half register (SP_VS_OUTPUT_REG/VPC requires 32-bit full reg)";
                return res;
            }
        }
    } else if (entry.stage == AirStage::Fragment) {
        refl.fs_fragcoord_compmask = v->fragcoord_compmask;
        refl.fs_face_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_FRONT_FACE);
        refl.fs_sample_id_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_SAMPLE_ID);
        refl.fs_sample_mask_in_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_SAMPLE_MASK_IN);
        refl.fs_coord_xy_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_FRAG_COORD);
        refl.fs_coord_zw_regid = VALIDREG(refl.fs_coord_xy_regid) ? (refl.fs_coord_xy_regid + 2u) : kInvalidReg;
        const uint32_t shading_rate_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_FRAG_SHADING_RATE);
        for (unsigned i = 0; i < 7u; ++i) {
            refl.fs_ij_regid[i] = ir3_find_sysval_regid(v, SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL + i);
        }
        // Exact A7XX SP_PS_CNTL_1.SYSVAL_REGS_COUNT formula (tu_shader.cc:2395-2414):
        uint32_t sysval_regs = 0;
        for (unsigned i = 0; i < 7u; ++i) {
            if (VALIDREG(refl.fs_ij_regid[i])) {
                sysval_regs += (i == static_cast<unsigned>(IJ_PERSP_CENTER_RHW)) ? 1u : 2u;
            }
        }
        for (uint32_t sv : {refl.fs_face_regid, refl.fs_sample_id_regid,
                            refl.fs_sample_mask_in_regid, shading_rate_regid}) {
            if (VALIDREG(sv)) sysval_regs += 1u;
        }
        for (uint32_t sv : {refl.fs_coord_xy_regid, refl.fs_coord_zw_regid}) {
            if (VALIDREG(sv)) sysval_regs += 2u;
        }
        refl.fs_sysval_regs_count = sysval_regs;

        refl.fs_depth_regid = ir3_find_output_regid(v, FRAG_RESULT_DEPTH);
        refl.fs_smask_out_regid = ir3_find_output_regid(v, FRAG_RESULT_SAMPLE_MASK);
        refl.fs_stencilref_regid = ir3_find_output_regid(v, FRAG_RESULT_STENCIL);
        if (VALIDREG(refl.fs_depth_regid)) refl.flags |= NM_AIR_REFL_WRITES_DEPTH;

        uint32_t fs_alias_comps = 0u;
        for (unsigned i = 0; i < 8u; ++i) {
            int oidx = ir3_find_output(v, static_cast<gl_varying_slot>(FRAG_RESULT_DATA0 + i));
            if (oidx >= 0) {
                const struct ir3_shader_output &fo = v->outputs[oidx];
                refl.fs_mrt_regid[i] = ir3_get_output_regid(&fo);
                if (VALIDREG(fo.regid) || fo.aliased_components) {
                    refl.fs_mrt_written_mask |= (1u << i);
                    if (fo.half) refl.fs_mrt_half_mask |= (1u << i);
                    fs_alias_comps += static_cast<uint32_t>(__builtin_popcount(fo.aliased_components & 0xFu));
                }
            }
        }
        {
            static const bool sLogAlias = []() {
                const char *e = std::getenv("NM_AIR_LOG_ALIAS_RT");
                return e && e[0] != '\0' && e[0] != '0';
            }();
            if (sLogAlias) {
                static std::atomic<uint64_t> g_fs_tot{0};
                static std::atomic<uint64_t> g_fs_hit{0};
                static std::atomic<uint64_t> g_fs_comps{0};
                const uint64_t t = g_fs_tot.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (fs_alias_comps > 0u) {
                    g_fs_hit.fetch_add(1u, std::memory_order_relaxed);
                    g_fs_comps.fetch_add(fs_alias_comps, std::memory_order_relaxed);
                }
                if (t == 1u || t == 25u || (t % 100u) == 0u) {
                    std::fprintf(stderr,
                                 "[NM-AIR] AliasRT: fs_aliased=%llu/%llu total_comps=%llu\n",
                                 static_cast<unsigned long long>(g_fs_hit.load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(t),
                                 static_cast<unsigned long long>(g_fs_comps.load(std::memory_order_relaxed)));
                }
            }
        }

        // Exact VPC varying LM transfer mask (tu_shader.cc:2487-2505)
        for (int i = ir3_next_varying(v, -1); i < static_cast<int>(v->inputs_count);
             i = ir3_next_varying(v, i)) {
            if (v->inputs[i].inloc >= v->total_in) continue;
            const unsigned loc = v->inputs[i].inloc;
            const unsigned ncomp = static_cast<unsigned>(util_last_bit(v->inputs[i].compmask));
            for (unsigned j = 0; j < ncomp; ++j) {
                const unsigned comploc = loc + j;
                if (comploc < 128u) refl.fs_varmask[comploc / 32u] |= (1u << (comploc % 32u));
            }
        }
        refl.fs_primid_loc = ir3_find_input_loc(v, VARYING_SLOT_PRIMITIVE_ID);
        refl.fs_viewid_loc = ir3_find_input_loc(v, VARYING_SLOT_VIEW_INDEX);

        // FS initial texture prefetch state (SP_PS_INITIAL_TEX_LOAD_{CNTL,CMD} + INDEX_CMD)
        refl.num_sampler_prefetch = std::min<uint32_t>(v->num_sampler_prefetch, NM_AIR_MAX_SAMPLER_PREFETCH);
        refl.prefetch_bary_type = static_cast<uint32_t>(v->prefetch_bary_type);
        refl.prefetch_end_of_quad = (v->prefetch_end_of_quad && !used_shfl_deriv) ? 1u : 0u;
        for (uint32_t i = 0; i < refl.num_sampler_prefetch; ++i) {
            const struct ir3_sampler_prefetch &sp = v->sampler_prefetch[i];
            NmAirSamplerPrefetch &dst = refl.sampler_prefetch[i];
            dst.src = sp.src;
            dst.bindless = sp.bindless ? 1u : 0u;
            dst.samp_id = sp.samp_id;
            dst.tex_id = sp.tex_id;
            dst.samp_bindless_id = sp.samp_bindless_id;
            dst.tex_bindless_id = sp.tex_bindless_id;
            dst.dst = sp.dst;
            dst.wrmask = sp.wrmask;
            dst.half_precision = sp.half_precision;
            dst.tex_opc = (sp.tex_opc == OPC_SAM) ? 0u : static_cast<uint8_t>(sp.tex_opc);
        }

        // Hard compile-time safety invariant (B1-P0.1 / #353 & v8 / #403): verify no FS varying slot
        // collided with a barycentric/sysval slot in v->inputs[], no active flat varying was allocated
        // to a 16-bit half register (flat.b cannot downconvert 32-bit VPC values), and any active
        // non-flat barycentric varying has a valid IJ sysval regid programmed!
        bool has_nonflat_bary = false;
        for (unsigned i = 0; i < v->inputs_count; ++i) {
            if (v->inputs[i].sysval && v->inputs[i].bary) {
                ir3_shader_destroy(shader);
                res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
                res.error_detail = "internal compiler error: FS input slot collided between sysval and barycentric varying";
                return res;
            }
            if (v->inputs[i].bary && v->inputs[i].flat && v->inputs[i].half &&
                v->inputs[i].compmask && v->inputs[i].inloc < v->total_in) {
                ir3_shader_destroy(shader);
                res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
                res.error_detail = "internal compiler error: FS flat varying allocated to 16-bit half register (flat.b requires 32-bit load)";
                return res;
            }
            if (v->inputs[i].bary && !v->inputs[i].flat && v->inputs[i].compmask &&
                v->inputs[i].inloc < v->total_in) {
                has_nonflat_bary = true;
            }
        }
        if (has_nonflat_bary) {
            bool any_ij = false;
            for (unsigned i = 0; i < 7u; ++i) {
                if (VALIDREG(refl.fs_ij_regid[i])) {
                    any_ij = true;
                    break;
                }
            }
            if (!any_ij || refl.fs_sysval_regs_count == 0u) {
                ir3_shader_destroy(shader);
                res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
                res.error_detail = "internal compiler error: FS uses non-flat barycentric varying without valid IJ sysval";
                return res;
            }
        }
    }

    // Export IR3 hardware input/output registers merged with our AIR metadata.
    res.meta.inputs.clear();
    for (unsigned i = 0; i < v->inputs_count; ++i) {
        NmAirIoSlot slot{};
        slot.slot = v->inputs[i].slot;
        slot.regid = v->inputs[i].regid;
        slot.inloc = v->inputs[i].inloc;
        slot.compmask = v->inputs[i].compmask;
        slot.half = v->inputs[i].half ? 1u : 0u;
        slot.sysval = v->inputs[i].sysval ? 1u : 0u;
        slot.bary = v->inputs[i].bary ? 1u : 0u;
        slot.flat = v->inputs[i].flat ? 1u : 0u;
        slot.interp_mode = v->inputs[i].flat ? 1u : 0u;
        if (auto iit = res.meta.input_interp_by_slot.find(slot.slot); iit != res.meta.input_interp_by_slot.end()) {
            slot.interp_mode = iit->second;
        }
        if (auto nit = res.meta.input_name_by_slot.find(slot.slot); nit != res.meta.input_name_by_slot.end()) {
            format_io_tag(nit->second, slot.name);
        }
        if (!slot.sysval) {
            if (entry.stage == AirStage::Vertex && slot.slot >= VERT_ATTRIB_GENERIC0)
                slot.location = slot.slot - VERT_ATTRIB_GENERIC0;
            else if (entry.stage == AirStage::Fragment && slot.slot >= VARYING_SLOT_VAR0)
                slot.location = slot.slot - VARYING_SLOT_VAR0;
        }
        res.meta.inputs.push_back(slot);
    }

    res.meta.outputs.clear();
    for (unsigned i = 0; i < v->outputs_count; ++i) {
        NmAirIoSlot slot{};
        slot.slot = v->outputs[i].slot;
        slot.regid = v->outputs[i].regid;
        slot.half = v->outputs[i].half ? 1u : 0u;
        slot.aliased_components = v->outputs[i].aliased_components;
        if (auto mit = res.meta.output_compmask_by_slot.find(slot.slot);
            mit != res.meta.output_compmask_by_slot.end() && mit->second != 0) {
            slot.compmask = mit->second;
        } else if (slot.slot == VARYING_SLOT_PSIZ || slot.slot == VARYING_SLOT_LAYER ||
                   slot.slot == VARYING_SLOT_VIEWPORT || slot.slot == FRAG_RESULT_DEPTH ||
                   slot.slot == FRAG_RESULT_SAMPLE_MASK || slot.slot == FRAG_RESULT_STENCIL) {
            slot.compmask = 0x1u;
        } else {
            slot.compmask = 0xFu;
        }
        if (auto nit = res.meta.output_name_by_slot.find(slot.slot); nit != res.meta.output_name_by_slot.end()) {
            format_io_tag(nit->second, slot.name);
        }
        if (entry.stage == AirStage::Fragment && slot.slot >= FRAG_RESULT_DATA0)
            slot.location = slot.slot - FRAG_RESULT_DATA0;
        else if (entry.stage == AirStage::Vertex && slot.slot >= VARYING_SLOT_VAR0)
            slot.location = slot.slot - VARYING_SLOT_VAR0;
        res.meta.outputs.push_back(slot);
    }

    if (cs) {
        for (unsigned i = 0; i < cs->ubo_state.num_enabled; ++i) {
            const struct ir3_ubo_range &r = cs->ubo_state.range[i];
            NmAirUboRange ur{};
            ur.binding = r.ubo.block;
            ur.desc_set = r.ubo.bindless_base;
            ur.bindless = r.ubo.bindless ? 1u : 0u;
            ur.start_bytes = r.start;
            ur.end_bytes = r.end;
            ur.dst_offset_bytes = r.offset;
            res.ubo_ranges.push_back(ur);
        }
        refl.imm_const_offset_vec4 = cs->allocs.max_const_offset_vec4;
    }

    // Exact Turnip tu_xs_get_immediates_packet_size_dwords() formula (tu_shader.cc:1836-1850):
    // On A740 (a7xx_gen2, load_shader_consts_via_preamble=false), immediates are uploaded via CP_LOAD_STATE6_*.
    if (cs && v->imm_state.values && v->imm_state.count > 0 &&
        !compiler->info->props.load_shader_consts_via_preamble) {
        const uint32_t base = cs->allocs.max_const_offset_vec4;
        const int32_t raw_vec4s = static_cast<int32_t>((v->imm_state.count + 3u) / 4u);
        const int32_t clamped_vec4s = std::max<int32_t>(
            std::min<int32_t>(raw_vec4s + static_cast<int32_t>(base), static_cast<int32_t>(v->constlen)) -
                static_cast<int32_t>(base),
            0);
        const uint32_t imm_dwords = static_cast<uint32_t>(clamped_vec4s) * 4u;
        if (imm_dwords > 0) {
            res.imm_words.assign(imm_dwords, 0u);
            const uint32_t copy_n = std::min<uint32_t>(imm_dwords, v->imm_state.count);
            std::memcpy(res.imm_words.data(), v->imm_state.values, copy_n * sizeof(uint32_t));
        }
    }

    ir3_shader_destroy(shader);
    res.status = NM_AIR_OK;
    return res;
#endif
}

} // namespace nm::air
