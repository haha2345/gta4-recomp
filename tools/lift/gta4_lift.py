#!/usr/bin/env python3
"""
tools/lift/gta4_lift.py

GTA IV: The Complete Edition (v1.2.0.59, x86-32 PE) static recompiler driver
built cleanly on top of third_party/pcrecomp/tools/lift/lift32_cpu.py.

Key capabilities:
  - Strict clean-room bounds: genuine .text RVA 0x00001000..0x00A72EFA
    (VA 0x00D91000..0x01802EFA), genuine CRT entry 0x0178922B.
  - Full instruction coverage (0 RECOMP_TODO): all DW8/pcrecomp opcodes plus
    the 10 MSVC 2012 / SSE3 / SSSE3 / SSE4.1 / SSE4.2 instructions in GTAIV.exe:
      palignr, movhlps, pcmpistri, cvttpd2dq, pmulld, int 0x29,
      addsubps, pinsrb, rcpss, roundps.
  - Whole-program inter-procedural EFLAGS liveness DCE + comiss/ucomiss+lahf
    peephole fusion (eliminates >50% of redundant flag & parity8 work).
  - Native 128-bit SIMD vectorization (Clang vector_size(16) / ARM64 NEON).
  - .reloc-driven GVA() constant folding (non-ASLR fixed 0x00D90000).
  - 16384-slot per-thread Inline Cache (GTA4_CALL_IC) for indirect calls.
  - Direct Native Override redirection (CRT memcpy/memset, RAGE zlib inflate*,
    atStringHash, Matrix34::Set) with weak fallbacks for standalone builds.
  - Instruction-weighted 256-chunk C emission (gta4_chunk_000..255.c,
    gta4_lifted_decls.h, gta4_lifted_table.c).
"""
from __future__ import annotations

import argparse
import collections
import glob
import heapq
import json
import os
import random
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]

_PCRECOMP_CANDIDATES = [
    os.environ.get("DW8_PCRECOMP_DIR", ""),
    os.path.join(os.environ.get("GTA4_BUILD_ROOT", "/tmp/gta4_deps_build"), "pcrecomp", "tools", "lift"),
    "/mnt/d/BaiduNetdiskDownload/wushuang7/dw8-recomp/third_party/pcrecomp/tools/lift",
    r"D:\BaiduNetdiskDownload\wushuang7\dw8-recomp\third_party\pcrecomp\tools\lift",
    str(REPO_ROOT.parent / "wushuang7" / "dw8-recomp" / "third_party" / "pcrecomp" / "tools" / "lift"),
]
for _cand in _PCRECOMP_CANDIDATES:
    if _cand and os.path.isfile(os.path.join(_cand, "lift32_cpu.py")):
        sys.path.insert(0, _cand)
        break

from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_OP_REG
import lift32_cpu
from lift32_cpu import (
    Lifter,
    R8H,
    R8L,
    R16,
    R32,
    REP_PREFIXES,
    STRING_OPS,
    load_bounds,
    reg_read,
    reg_write,
)

_DEFAULT_GAME_DIR = os.environ.get("GTA4_GAME_DIR") or str(REPO_ROOT.parent / "Grand Theft Auto IV-TCE")
DEFAULT_PE = os.environ.get("GTA4_PE_PATH") or os.path.join(_DEFAULT_GAME_DIR, "GTAIV.exe")
DEFAULT_FUNCS = str(REPO_ROOT / "analysis" / "GTAIV_funcs.txt")
DEFAULT_CFG = str(REPO_ROOT / "analysis" / "GTAIV_cfg.json")
DEFAULT_RTTI = str(REPO_ROOT / "analysis" / "rtti_seeds.json")
DEFAULT_OUT_DIR = str(REPO_ROOT / "generated" / "chunks")
DEFAULT_TEXT_START = 0x00D91000
DEFAULT_TEXT_END = 0x01802EFA
DEFAULT_NUM_CHUNKS = 256

# ---- EFLAGS bitmask constants ----
F_CF = 1 << 0
F_ZF = 1 << 1
F_SF = 1 << 2
F_OF = 1 << 3
F_PF = 1 << 4
F_AF = 1 << 5
ALL_FLAGS = F_CF | F_ZF | F_SF | F_OF | F_PF | F_AF
LOGIC_FLAGS = F_CF | F_ZF | F_SF | F_OF | F_PF
INCDEC_FLAGS = F_ZF | F_SF | F_OF | F_PF | F_AF
SHIFT_FLAGS = F_CF | F_ZF | F_SF | F_PF

COND_FLAGS_SUFFIX = {
    "e": F_ZF, "z": F_ZF, "ne": F_ZF, "nz": F_ZF,
    "be": F_CF | F_ZF, "na": F_CF | F_ZF,
    "a": F_CF | F_ZF, "nbe": F_CF | F_ZF,
    "b": F_CF, "c": F_CF, "nae": F_CF,
    "ae": F_CF, "nb": F_CF, "nc": F_CF,
    "l": F_SF | F_OF, "nge": F_SF | F_OF,
    "ge": F_SF | F_OF, "nl": F_SF | F_OF,
    "le": F_ZF | F_SF | F_OF, "ng": F_ZF | F_SF | F_OF,
    "g": F_ZF | F_SF | F_OF, "nle": F_ZF | F_SF | F_OF,
    "s": F_SF, "ns": F_SF,
    "o": F_OF, "no": F_OF,
    "p": F_PF, "pe": F_PF, "np": F_PF, "po": F_PF,
    "ecxz": 0, "cxz": 0,
}

FCMOV_FLAGS_SUFFIX = {
    "b": F_CF, "nb": F_CF,
    "e": F_ZF, "ne": F_ZF,
    "be": F_CF | F_ZF, "nbe": F_CF | F_ZF,
    "u": F_PF, "nu": F_PF,
}

NO_FLAG_MNEMONICS = frozenset((
    "mov", "movzx", "movsx", "lea", "push", "pop", "xchg", "bswap",
    "cbw", "cwde", "cwd", "cdq", "leave", "enter",
    "lds", "les", "lfs", "lgs", "lss",
    "not", "div", "idiv",
    "nop", "hint_nop", "wait", "fwait", "fnop", "pause",
    "cld", "std", "stmxcsr", "ldmxcsr", "cpuid", "xlat", "xlatb",
    "jmp", "loop", "ret", "retn", "retf",
))

NO_FLAG_STRING_BASES = frozenset((
    "movsb", "movsw", "movsd",
    "stosb", "stosw", "stosd",
    "lodsb", "lodsw", "lodsd",
))

NO_FLAG_FPU_MNEMONICS = frozenset((
    "fld", "fild", "fldz", "fld1", "fldpi", "fldl2e", "fldl2t", "fldlg2", "fldln2",
    "fst", "fstp", "fist", "fistp", "fisttp", "fprem", "fprem1",
    "fchs", "fabs", "fsqrt", "fsin", "fcos", "fptan", "fpatan",
    "frndint", "fscale", "fsincos", "fyl2x", "fyl2xp1", "f2xm1", "fxtract",
    "ftst", "fxch", "fxam",
    "fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr",
    "faddp", "fsubp", "fsubrp", "fmulp", "fdivp", "fdivrp",
    "fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr",
    "ficom", "ficomp",
    "fcom", "fcomp", "fcompp", "fucom", "fucomp", "fucompp",
    "fnstsw", "fstsw", "fnstcw", "fstcw", "fldcw",
    "fnclex", "fclex", "fninit", "finit", "ffree", "fldenv", "fnstenv",
    "fnsave", "fsave", "frstor",
))

SSE_FLAG_WRITERS = frozenset(("ucomiss", "comiss", "ucomisd", "comisd", "pcmpistri"))
FPU_FLAG_WRITERS = frozenset(("fcomi", "fucomi", "fcomip", "fucomip", "fcompi", "fucompi"))

# Direct CRT overrides (implemented unconditionally in runtime/core/dispatch.c)
CRT_DIRECT_OVERRIDES = {
    0x01789670: "gta4_crt_native_memmove",  # memmove
    0x0178CB90: "gta4_crt_native_memmove",  # memcpy
    0x01789CC0: "gta4_crt_native_memset",   # memset
}

# Native hot-path overrides (original body also lifted as L_XXXXXXXX_orig with weak fallback)
NATIVE_DIRECT_OVERRIDES = {
    0x00DAA2F0: "gta4_native_real_inflateReset",
    0x00DAA380: "gta4_native_real_inflateInit2_",
    0x00DAA540: "gta4_native_real_inflate",
    0x00DABA40: "gta4_native_real_inflateEnd",
    0x010086C0: "gta4_native_inflateInit_",
    0x010086E0: "gta4_native_inflateInit2_",
    0x010088A0: "gta4_native_inflateEnd",
    0x010089B0: "gta4_native_inflate",
    0x00D9BA60: "gta4_native_atStringHash",
    0x00DC2AF0: "gta4_native_Matrix34_Set",
    0x00DC2A40: "gta4_native_Matrix34_Transform",
    0x00DC2820: "gta4_native_Matrix34_Dot",
    0x010008D0: "gta4_native_Matrix34_FromQuat",
    0x010012E0: "gta4_native_Quat_Slerp",
    0x01740220: "gta4_native_quat_unpack_comp",
    0x01740450: "gta4_native_quat_unpack_1010102",
    0x01216B50: "gta4_native_lut_lerp4",
    0x00DBC6A0: "gta4_native_grc_set_vs_const_f",
    0x00DBC480: "gta4_native_grc_set_ps_const_f",
    0x00DB20D0: "gta4_native_grc_push_vs_const_f",
    0x00DB25B0: "gta4_native_grc_push_ps_const_f",
    0x0178A7D5: "gta4_native_libm_sse2_pow",
    0x00D9F5D0: "gta4_native_rage_rsqrt_fpu",
    0x00DC1E40: "gta4_native_grc_frustum_cull_sphere",
    0x01213F30: "gta4_native_rage_wave_accum",
    0x01238120: "gta4_native_ped_bone_xform_15",
    0x01238230: "gta4_native_ped_bone_xform_10",
    0x00DB1970: "gta4_native_grc_set_render_state",
    0x00FC7000: "gta4_native_cr_anim_blend_add",
    0x00FC71F0: "gta4_native_cr_anim_blend_avg",
    0x00FC7660: "gta4_native_cr_anim_blend_max",
    0x00DC07F0: "gta4_native_Matrix44_Multiply",
    0x00DC0CD0: "gta4_native_grc_set_wvp_consts",
    0x00DC7C40: "gta4_native_grc_set_texture_and_samplers",
    0x00DC7170: "gta4_native_grc_effect_set_vs",
    0x00DC72B0: "gta4_native_grc_effect_set_ps",
    0x00DC73E0: "gta4_native_grc_effect_apply_pass",
    0x00DB55C0: "gta4_native_grc_replay_cmdbuf_single",
    0x010334F0: "gta4_native_grc_replay_cmdbuf_multi",
    0x012AF0F0: "gta4_native_CFont_Initialise",
    0x012B2BB0: "gta4_native_CFont_ReloadFonts",
    0x012AF920: "gta4_native_CFont_IsAsianCodepoint",
    0x012A00A0: "gta4_native_CFont_MapChar",
    0x012AC7C0: "gta4_native_CFont_GetCharSize",
    0x012ABDE0: "gta4_native_CFont_GetCharSizeNormal",
    0x012AC1E0: "gta4_native_CFont_GetStringWidth",
    0x012AC6C0: "gta4_native_CFont_GetNextWord",
    0x012B1140: "gta4_native_CFont_RenderChar",
    0x00DD4C50: "gta4_native_grc_portal_frustum_cull",
    0x00DF6BE0: "gta4_native_cr_skel_update_world_mats",
    0x00F95C10: "gta4_native_Matrix34_RotateAxis",
    0x00FC7870: "gta4_native_cr_anim_blend_dispatch",
    0x00FCAFD0: "gta4_native_cr_anim_eval_vec4",
    0x00FCB8B0: "gta4_native_cr_anim_sibling_eval_a",
    0x00FD5180: "gta4_native_cr_anim_eval_bone_pose",
    0x00FD6E50: "gta4_native_cr_anim_sibling_eval_b",
    0x01184450: "gta4_native_bt_sap_sweep_insert",
    0x01212AC0: "gta4_native_aud_biquad4_svf",
    0x0121FC40: "gta4_native_aud_voice_combine_params",
    0x01228280: "gta4_native_aud_category_tree_walk",
    0x01236EB0: "gta4_native_aud_dir_atten_5ch",
    0x012402B0: "gta4_native_aud_spatial_doppler_gain",
    0x01241830: "gta4_native_aud_biquad_bank_ftz",
    0x01241F50: "gta4_native_aud_fir8_delay_mix",
    0x01483640: "gta4_native_bvh_collect_aabb_leaves",
    0x01492D30: "gta4_native_vis_obb_hull_cull",
    0x014E58E0: "gta4_native_ph_bucket_weight_norm",
    0x01583280: "gta4_native_skel_bone_slerp_xform",
    0x00FCAA40: "gta4_native_vec4_bitwise_select",
    0x01028950: "gta4_native_bitpack_read_field",
    0x010BFF30: "gta4_native_dequant_s16x3_vertex",
    0x010C2B60: "gta4_native_slot_table64_lookup_or_insert",
    0x012096C0: "gta4_native_ring_slot_advance_or10",
    0x01213BD0: "gta4_native_aud_pcm16_to_f32",
    0x01227440: "gta4_native_aud_ima_adpcm_decode",
    0x012E2080: "gta4_hook_creplay_set_enabled",
    0x012E3A90: "gta4_hook_creplay_init",
    0x01352710: "gta4_native_pool_find_by_key8",
    0x0147E600: "gta4_native_timecycle_calc_alpha",
    0x00DC0BF0: "gta4_hook_grc_viewport_set_current",
    0x01268F70: "gta4_ui_phase_CRenderPhaseHudOverlay",
    0x012B5290: "gta4_hook_shadow_night_gate",
    0x012B8AC0: "gta4_hook_rp_cascade_build",
    0x012BBB50: "gta4_hook_shadow_cascade_bounds",
    0x012BD2D0: "gta4_hook_shadow_cascade_res",
    0x012BE2A0: "gta4_hook_rp_cascade_render",
    0x01491AB0: "gta4_ui_phase_PreRenderViewport",
    0x014E9420: "gta4_hook_refl_rt_dim_b",
    0x014E9690: "gta4_hook_refl_rt_dim_a",
    0x016E18D0: "gta4_hook_rp_reflection",
    0x016F8730: "gta4_hook_rp_deferred_lights",
    0x016F8BC0: "gta4_hook_rp_deferred_tail",
    0x01706C10: "gta4_hook_rp_water_refl",
    0x01707130: "gta4_hook_rp_water_surf",
    0x00F3DB20: "gta4_hook_suppress_pc_cursor",
    0x013C2530: "gta4_native_vis_entity_flags_check",
    0x0146BA40: "gta4_native_vis_lod_hierarchy_select",
    0x014743A0: "gta4_native_vis_aabb_dist_lod",
    0x01475CB0: "gta4_native_vis_frustum_test_a",
    0x01475D70: "gta4_native_vis_frustum_test_b",
    0x014767A0: "gta4_native_vis_interior_room_scan",
    0x014777F0: "gta4_native_vis_portal_clip_poly",
    0x01477990: "gta4_native_vis_sector_portal_traverse",
    0x01478680: "gta4_native_vis_entity_batch_cull",
    0x01479260: "gta4_native_vis_render_list_emit_a",
    0x01479400: "gta4_native_vis_render_list_emit_b",
    0x014934E0: "gta4_native_vis_occluder_hull_build",
    0x01493D30: "gta4_native_vis_occluder_quad_test",
    0x00D9E020: "gta4_native_rage_sqrt_fpu",
    0x00D9E1A0: "gta4_native_rage_vec3_dot_fpu",
    0x0101FE90: "gta4_native_ph_narrowphase_a",
    0x01153270: "gta4_native_ph_support_point_reduce",
    0x01199040: "gta4_native_ph_contact_manifold_gen",
    0x01617B00: "gta4_native_ph_convex_clip_step",
    0x011FD0A0: "gta4_native_aud_controller_tick",
    0x0121B280: "gta4_native_aud_buffer_resample_mix",
    0x01225A00: "gta4_native_aud_env_reverb_eval",
    0x0123DB80: "gta4_native_aud_voice_update_3d",
    0x0123F600: "gta4_native_aud_spatial_attenuate_mix",
    0x01242A50: "gta4_native_aud_mixer_frame_step",
}

TERMINATORS_NO_FALLTHROUGH = frozenset((
    "ret", "retn", "retf", "iret", "iretd", "hlt", "int", "int3", "ud2",
))


def _base_mnemonic(insn) -> str:
    m = insn.mnemonic
    if m.startswith("lock "):
        m = m[5:]
    parts = m.split()
    if parts and parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
        return parts[1]
    return parts[-1] if parts else m


def _is_noreturn_insn(insn) -> bool:
    m = _base_mnemonic(insn)
    if m in TERMINATORS_NO_FALLTHROUGH:
        return True
    if m == "int" and insn.operands and insn.operands[0].type == X86_OP_IMM:
        return (insn.operands[0].imm & 0xFF) == 0x29
    return False


def _can_fall_through(insn) -> bool:
    if _is_noreturn_insn(insn):
        return False
    return _base_mnemonic(insn) not in ("jmp", "ret", "retn", "retf")


class GTA4Lifter(Lifter):
    """Static recompiler lifter for GTAIV.exe with 10 new MSVC 2012/SSE4.2
    opcodes, comiss+lahf fused EFLAGS DCE, NEON vectorization, and 16384-slot IC."""

    def __init__(self, pe_path, image_base, image_size, read_va=None):
        super().__init__(pe_path, image_size, read_va)
        self.image_lo = image_base
        self.image_hi = image_base + image_size
        # Telemetry
        self.stat_dead_flags = 0
        self.stat_minimal_flags = 0
        self.stat_full_flags = 0
        self.stat_dead_cmp_test = 0
        self.stat_zero_xor = 0
        self.stat_logic_cf_zf = 0
        self.stat_lahf_fused = 0
        self.stat_icall_sites = 0

    def is_sse(self, insn):
        m = insn.mnemonic
        if m in (
            "haddps", "movlhps", "movhlps", "movhps", "movhpd",
            "pcmpistri", "cvttpd2dq", "pmulld",
            "addsubps", "pinsrb", "rcpss", "roundps",
            "stmxcsr", "ldmxcsr",
        ):
            return True
        if m in ("pmaxsw", "palignr"):
            return any(self._is_xmm(o) for o in insn.operands)
        return super().is_sse(insn)

    def sse(self, insn):
        m = insn.mnemonic
        ops = insn.operands
        d = ops[0]
        s = ops[1] if len(ops) > 1 else None

        if m == "stmxcsr":
            return [f"wr32({self.addr_expr(insn, d)}, gta4_cpu_stmxcsr(c));"]
        if m == "ldmxcsr":
            return [f"gta4_cpu_ldmxcsr(c, rd32({self.addr_expr(insn, d)}));"]

        # ---- Inherited DW8 extensions ----
        if m == "haddps":
            return [f"sse_haddps(&c->xmm[{self._xi(d)}], {self._xm(insn, s)});"]
        if m == "movlhps":
            return [f"sse_movlhps(&c->xmm[{self._xi(d)}], c->xmm[{self._xi(s)}]);"]
        if m == "pmaxsw":
            return [f"sse_pmaxsw(&c->xmm[{self._xi(d)}], {self._xm(insn, s)});"]

        # ---- 9 new GTA IV SSE/SSSE3/SSE4.1/SSE4.2 instructions ----
        if m == "palignr":
            imm = (ops[2].imm & 0xFF) if len(ops) > 2 else 0
            return [f"sse_palignr(&c->xmm[{self._xi(d)}], {self._xm(insn, s)}, 0x{imm:02X}u);"]
        if m == "movhlps":
            return [f"sse_movhlps(&c->xmm[{self._xi(d)}], c->xmm[{self._xi(s)}]);"]
        if m in ("movhps", "movhpd"):
            if self._is_xmm(d):
                if self._is_xmm(s):
                    return [f"c->xmm[{self._xi(d)}].u64[1] = c->xmm[{self._xi(s)}].u64[0];"]
                return [f"c->xmm[{self._xi(d)}].u64[1] = rd64({self.addr_expr(insn, s)});"]
            return [f"wr64({self.addr_expr(insn, d)}, c->xmm[{self._xi(s)}].u64[1]);"]
        if m == "pcmpistri":
            imm = (ops[2].imm & 0xFF) if len(ops) > 2 else 0
            return [f"sse_pcmpistri(c, c->xmm[{self._xi(d)}], {self._xm(insn, s)}, 0x{imm:02X}u);"]
        if m == "cvttpd2dq":
            return [f"sse_cvttpd2dq(&c->xmm[{self._xi(d)}], {self._xm(insn, s)});"]
        if m == "pmulld":
            return [f"sse_pmulld(&c->xmm[{self._xi(d)}], {self._xm(insn, s)});"]
        if m == "addsubps":
            return [f"sse_addsubps(&c->xmm[{self._xi(d)}], {self._xm(insn, s)});"]
        if m == "pinsrb":
            imm = (ops[2].imm & 0xFF) if len(ops) > 2 else 0
            return [f"sse_pinsrb(&c->xmm[{self._xi(d)}], (uint32_t)({self.src(insn, s)}), 0x{imm:02X}u);"]
        if m == "rcpss":
            xd = self._xi(d)
            if self._is_xmm(s):
                return [f"sse_rcpss(&c->xmm[{xd}], c->xmm[{self._xi(s)}]);"]
            return [f"c->xmm[{xd}].f32[0] = 1.0f / rdss({self.addr_expr(insn, s)});"]
        if m == "roundps":
            imm = (ops[2].imm & 0xFF) if len(ops) > 2 else 0
            return [f"sse_roundps(&c->xmm[{self._xi(d)}], {self._xm(insn, s)}, 0x{imm:02X}u);"]

        # ---- Native 128-bit SIMD vectorization ----
        if m in ("addps", "subps", "mulps", "divps", "addpd", "subpd", "mulpd", "divpd"):
            xd = self._xi(d)
            vfield = "v2f64" if m.endswith("pd") else "v4f32"
            cop = {"add": "+", "sub": "-", "mul": "*", "div": "/"}[m[:-2]]
            return [f"c->xmm[{xd}].{vfield} {cop}= ({self._xm(insn, s)}).{vfield};"]

        if m in ("minps", "maxps", "minpd", "maxpd"):
            xd = self._xi(d)
            return [f"c->xmm[{xd}] = sse_vec_{m}(c->xmm[{xd}], {self._xm(insn, s)});"]

        if m in lift32_cpu.SSE_BITWISE:
            xd = self._xi(d)
            op = lift32_cpu.SSE_BITWISE[m]
            if op == "^" and self._is_xmm(d) and self._is_xmm(s) and xd == self._xi(s):
                return [f"c->xmm[{xd}].v4u32 = (gta4_v4u32){{0u, 0u, 0u, 0u}};"]
            src = self._xm(insn, s)
            if op == "andn":
                return [f"{{ XMM _s = {src}; c->xmm[{xd}].v4u32 = (~c->xmm[{xd}].v4u32) & _s.v4u32; }}"]
            return [f"c->xmm[{xd}].v4u32 {op}= ({src}).v4u32;"]

        if m in ("shufps", "shufpd", "pshufd"):
            xd = self._xi(d)
            imm = (ops[2].imm & 0xFF) if len(ops) > 2 else 0
            src = self._xm(insn, s)
            if m == "shufps":
                return [f"GTA4_SHUFFLE_PS(c->xmm[{xd}], {src}, {imm & 3}, {(imm >> 2) & 3}, {(imm >> 4) & 3}, {(imm >> 6) & 3});"]
            if m == "pshufd":
                return [f"GTA4_PSHUFD(c->xmm[{xd}], {src}, {imm & 3}, {(imm >> 2) & 3}, {(imm >> 4) & 3}, {(imm >> 6) & 3});"]
            return [f"GTA4_SHUFFLE_PD(c->xmm[{xd}], {src}, {imm & 1}, {(imm >> 1) & 1});"]

        if m in ("unpcklps", "unpckhps", "unpcklpd", "unpckhpd"):
            xd = self._xi(d)
            macro = {
                "unpcklps": "GTA4_UNPCKLPS",
                "unpckhps": "GTA4_UNPCKHPS",
                "unpcklpd": "GTA4_UNPCKLPD",
                "unpckhpd": "GTA4_UNPCKHPD",
            }[m]
            return [f"{macro}(c->xmm[{xd}], {self._xm(insn, s)});"]

        if m in lift32_cpu.SSE_PINT:
            xd = self._xi(d)
            cop, bits, _n = lift32_cpu.SSE_PINT[m]
            vfield = {8: "v16u8", 16: "v8u16", 32: "v4u32", 64: "v2u64"}[bits]
            return [f"c->xmm[{xd}].{vfield} {cop}= ({self._xm(insn, s)}).{vfield};"]

        if m == "pmullw":
            xd = self._xi(d)
            return [f"c->xmm[{xd}].v8u16 *= ({self._xm(insn, s)}).v8u16;"]

        if m in lift32_cpu.SSE_PCMP:
            xd = self._xi(d)
            cop, bits, sgn = lift32_cpu.SSE_PCMP[m]
            ufield = {8: "v16u8", 16: "v8u16", 32: "v4u32"}[bits]
            cfield = ufield if sgn == "u" else {8: "v16i8", 16: "v8i16", 32: "v4i32"}[bits]
            return [f"{{ XMM _s = {self._xm(insn, s)}; c->xmm[{xd}].{ufield} = (gta4_{ufield})(c->xmm[{xd}].{cfield} {cop} _s.{cfield}); }}"]

        mm = lift32_cpu.SSE_CMP_RE.match(m)
        if mm and mm.group(2) in ("ps", "pd"):
            xd = self._xi(d)
            pred, wide = mm.group(1), (mm.group(2) == "pd")
            ffield, ufield, utype = ("v2f64", "v2u64", "gta4_v2u64") if wide else ("v4f32", "v4u32", "gta4_v4u32")
            pred_expr = {
                "eq":    f"({utype})(_d == _s)",
                "lt":    f"({utype})(_d < _s)",
                "le":    f"({utype})(_d <= _s)",
                "unord": f"(({utype})(_d != _d) | ({utype})(_s != _s))",
                "neq":   f"(~({utype})(_d == _s))",
                "nlt":   f"(~({utype})(_d < _s))",
                "nle":   f"(~({utype})(_d <= _s))",
                "ord":   f"(~(({utype})(_d != _d) | ({utype})(_s != _s)))",
            }[pred]
            return [f"{{ gta4_{ffield} _d = c->xmm[{xd}].{ffield}, _s = ({self._xm(insn, s)}).{ffield}; c->xmm[{xd}].{ufield} = {pred_expr}; }}"]

        return super().sse(insn)

    def fpu(self, insn):
        if insn.mnemonic == "fxam":
            return ["op_fxam(c);"]
        return super().fpu(insn)

    # ---- Peephole identification of comiss/ucomiss + lahf [+ test ah, imm] ----
    def _find_lahf_fusions(self, insns, labels):
        """Identify (ucomiss/comiss/ucomisd/comisd + lahf [+ test ah, imm]) sequences.

        Returns a dict mapping start index `i` -> fusion tuple:
          ("tri", i+2, test_imm, ah_dead)  or  ("pair", i+1, None, False)
        """
        fusions = {}
        n = len(insns)
        i = 0
        while i + 1 < n:
            ins0 = insns[i]
            ins1 = insns[i + 1]
            if (
                ins0.address + ins0.size == ins1.address
                and ins0.mnemonic in ("ucomiss", "comiss", "ucomisd", "comisd")
                and ins1.mnemonic == "lahf"
                and ins1.address not in labels
            ):
                if (
                    i + 2 < n
                    and ins1.address + ins1.size == insns[i + 2].address
                    and insns[i + 2].address not in labels
                    and insns[i + 2].mnemonic == "test"
                    and len(insns[i + 2].operands) == 2
                    and insns[i + 2].operands[0].type == X86_OP_REG
                    and self.md.reg_name(insns[i + 2].operands[0].reg) == "ah"
                    and insns[i + 2].operands[1].type == X86_OP_IMM
                ):
                    imm = insns[i + 2].operands[1].imm & 0xFF
                    ah_dead = self._is_ah_dead_after(insns, i + 3, labels)
                    fusions[i] = ("tri", i + 2, imm, ah_dead)
                    i += 3
                    continue
                fusions[i] = ("pair", i + 1, None, False)
                i += 2
                continue
            i += 1
        return fusions

    def _is_ah_dead_after(self, insns, start_idx, labels):
        """Conservatively return True iff EAX/AX/AH is definitely overwritten before
        any read or control-flow transfer starting at `start_idx`."""
        n = len(insns)
        for k in range(start_idx, min(n, start_idx + 12)):
            ins = insns[k]
            if k > 0 and insns[k - 1].address + insns[k - 1].size != ins.address:
                return False
            if ins.address in labels:
                return False
            m = ins.mnemonic
            ops = ins.operands
            if m in TERMINATORS_NO_FALLTHROUGH or m in ("jmp", "call", "lahf", "sahf", "pushad", "pusha") or m.startswith(("j", "loop", "rep")):
                return False
            # Check if any operand reads eax/ax/ah/al
            reads_ax = False
            writes_full_eax_or_ah = False
            if m in ("cdq", "cwde", "cbw", "mul", "imul", "div", "idiv", "xlat", "xlatb", "scasb", "scasw", "scasd", "stosb", "stosw", "stosd", "lodsb", "lodsw", "lodsd"):
                return False
            if m in ("mov", "movzx", "movsx", "lea") and len(ops) >= 2:
                # Source operand (ops[1]) read check
                if self._op_reads_eax_family(ops[1]) or self._op_addr_reads_eax(ops[0]):
                    return False
                if ops[0].type == X86_OP_REG and self.md.reg_name(ops[0].reg) in ("eax", "ax", "ah"):
                    return True
            elif m == "xor" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg == ops[1].reg:
                if self.md.reg_name(ops[0].reg) in ("eax", "ax", "ah"):
                    return True
            elif m == "pop" and len(ops) == 1 and ops[0].type == X86_OP_REG:
                if self.md.reg_name(ops[0].reg) in ("eax", "ax"):
                    return True
            else:
                for op in ops:
                    if self._op_reads_eax_family(op) or self._op_addr_reads_eax(op):
                        return False
        return False

    def _op_reads_eax_family(self, op):
        if op.type == X86_OP_REG:
            return self.md.reg_name(op.reg) in ("eax", "ax", "ah", "al")
        if op.type == X86_OP_MEM:
            return self._op_addr_reads_eax(op)
        return False

    def _op_addr_reads_eax(self, op):
        if op.type != X86_OP_MEM:
            return False
        if op.mem.base and self.md.reg_name(op.mem.base) in ("eax", "ax", "ah", "al"):
            return True
        if op.mem.index and self.md.reg_name(op.mem.index) in ("eax", "ax", "ah", "al"):
            return True
        return False

    # ---- Sound EFLAGS use/def model ----
    def _insn_flag_effects(self, insn):
        m = insn.mnemonic
        ops = insn.operands

        if m.startswith("lock "):
            return (ALL_FLAGS, 0)

        parts = m.split()
        if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
            m = parts[1]
            parts = [m]

        if self.is_sse(insn):
            if m in SSE_FLAG_WRITERS:
                return (0, ALL_FLAGS)
            return (0, 0)

        if m[0] == "f":
            if m in FPU_FLAG_WRITERS:
                return (0, ALL_FLAGS)
            if m.startswith("fcmov"):
                uf = FCMOV_FLAGS_SUFFIX.get(m[5:])
                return (uf, 0) if uf is not None else (ALL_FLAGS, 0)
            if m in NO_FLAG_FPU_MNEMONICS:
                return (0, 0)
            return (ALL_FLAGS, 0)

        if m.startswith("prefetch"):
            return (0, 0)

        if m in NO_FLAG_MNEMONICS:
            return (0, 0)

        if parts[0] in REP_PREFIXES or parts[0] in STRING_OPS:
            rep = parts[0] if len(parts) > 1 else None
            base = parts[1] if rep else parts[0]
            if base in NO_FLAG_STRING_BASES:
                return (0, 0)
            if base in ("scasb", "scasw", "scasd", "cmpsb", "cmpsw", "cmpsd"):
                return (0, 0) if rep else (0, ALL_FLAGS)
            return (ALL_FLAGS, 0)

        if m == "call":
            if ops and ops[0].type == X86_OP_IMM:
                tgt = ops[0].imm & 0xFFFFFFFF
                if tgt == insn.address + insn.size:
                    return (0, 0)
                if tgt in CRT_DIRECT_OVERRIDES or tgt in NATIVE_DIRECT_OVERRIDES:
                    return (0, 0)
                callee_map = getattr(self, "interproc_entry_live_in", None)
                kill_map = getattr(self, "interproc_must_kill", None)
                if callee_map is not None and tgt in callee_map:
                    km = kill_map[tgt] if (kill_map is not None and tgt in kill_map) else 0
                    return (callee_map[tgt], km)
            elif (
                ops
                and ops[0].type == X86_OP_MEM
                and ops[0].mem.base == 0
                and ops[0].mem.index == 0
                and self.seg_name(ops[0]) != "fs"
            ):
                iat_vas = getattr(self, "iat_slot_vas", None)
                if iat_vas and (ops[0].mem.disp & 0xFFFFFFFF) in iat_vas:
                    return (0, 0)
            return (ALL_FLAGS, 0)

        if m.startswith("j"):
            uf = COND_FLAGS_SUFFIX.get(m[1:])
            return (uf, 0) if uf is not None else (ALL_FLAGS, 0)
        if m.startswith("cmov"):
            uf = COND_FLAGS_SUFFIX.get(m[4:])
            return (uf, 0) if uf is not None else (ALL_FLAGS, 0)
        if m.startswith("set") and m != "setssbsy":
            uf = COND_FLAGS_SUFFIX.get(m[3:])
            return (uf, 0) if uf is not None else (ALL_FLAGS, 0)
        if m in ("loope", "loopz", "loopne", "loopnz"):
            return (F_ZF, 0)

        if m in ("add", "sub", "cmp", "neg"):
            return (0, ALL_FLAGS)
        if m in ("and", "or", "xor", "test"):
            return (0, LOGIC_FLAGS)
        if m in ("inc", "dec"):
            return (0, INCDEC_FLAGS)
        if m in ("adc", "sbb"):
            return (F_CF, ALL_FLAGS)

        if m in ("shl", "sal", "shr", "sar"):
            if len(ops) == 1:
                return (0, SHIFT_FLAGS)
            if len(ops) > 1 and ops[1].type == X86_OP_IMM and (ops[1].imm & 31) != 0:
                return (0, SHIFT_FLAGS)
            return (0, 0)

        if m in ("rol", "ror", "shld", "shrd"):
            return (0, 0)
        if m in ("rcl", "rcr"):
            return (F_CF, 0)
        if m in ("mul", "imul"):
            return (0, F_CF | F_OF)
        if m in ("bsf", "bsr"):
            return (0, F_ZF)
        if m in ("bt", "bts", "btr", "btc"):
            return (0, F_CF)
        if m in ("xadd", "cmpxchg"):
            return (0, ALL_FLAGS)

        if m == "sahf":
            return (0, F_CF | F_PF | F_AF | F_ZF | F_SF)
        if m == "lahf":
            return (F_CF | F_PF | F_AF | F_ZF | F_SF, 0)
        if m in ("pushfd", "pushf"):
            return (ALL_FLAGS, 0)
        if m in ("popfd", "popf"):
            return (0, ALL_FLAGS)
        if m == "aaa":
            return (F_AF, F_AF | F_CF)

        return (ALL_FLAGS, 0)

    def _analyze_flags(self, insns, labels, ret_live_out=ALL_FLAGS, fusions=None, entry_va=None):
        """Sound CFG backward liveness analysis over arithmetic EFLAGS, respecting
        comiss/ucomiss + lahf [+ test ah, imm] peephole fusions."""
        n = len(insns)
        if n == 0:
            return ([], 0)

        fusions = fusions or {}
        callee_map = getattr(self, "interproc_entry_live_in", None)
        addr_to_idx = {ins.address: i for i, ins in enumerate(insns)}
        effects = [self._insn_flag_effects(ins) for ins in insns]

        # Adjust effects for fused comiss+lahf[+test]:
        # The group reads 0 incoming flags and writes only the final flags (ALL_FLAGS for tri,
        # or F_CF|F_ZF|F_PF|F_OF|F_SF|F_AF for pair without intermediate AF/SF read).
        for i, f_info in fusions.items():
            kind, end_idx, _imm, _ah_dead = f_info
            if kind == "tri":
                # i (comiss) and i+1 (lahf) become pure internal dataflow; i+2 (test) kills LOGIC_FLAGS
                effects[i] = (0, F_AF)
                effects[i + 1] = (0, 0)
                effects[i + 2] = (0, LOGIC_FLAGS)
            else:
                # pair: comiss writes ALL_FLAGS; lahf reads nothing externally from BEFORE comiss!
                effects[i] = (0, ALL_FLAGS)
                effects[i + 1] = (0, 0)

        leaders = {0}
        for i, ins in enumerate(insns):
            if ins.address in labels:
                leaders.add(i)
            m = ins.mnemonic
            if m.startswith("lock "):
                m = m[5:]
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                m = parts[1]
            if (
                _is_noreturn_insn(ins)
                or m == "jmp"
                or (m.startswith("j") and self._cond(m) is not None)
                or m in ("loop", "loope", "loopz", "loopne", "loopnz")
            ):
                if i + 1 < n:
                    leaders.add(i + 1)
            if i + 1 < n and ins.address + ins.size != insns[i + 1].address:
                leaders.add(i + 1)

        block_starts = sorted(leaders)
        num_b = len(block_starts)
        idx_to_block = {s: b for b, s in enumerate(block_starts)}

        gen_b = [0] * num_b
        kill_b = [0] * num_b
        succs = [[] for _ in range(num_b)]
        exit_mask_b = [0] * num_b

        def ext_target_live(tva):
            if tva in CRT_DIRECT_OVERRIDES or tva in NATIVE_DIRECT_OVERRIDES:
                return 0
            if callee_map is not None and tva in callee_map:
                return callee_map[tva]
            return ALL_FLAGS

        for b in range(num_b):
            s = block_starts[b]
            e = block_starts[b + 1] if b + 1 < num_b else n

            g = 0
            k = 0
            for i in range(e - 1, s - 1, -1):
                u, d = effects[i]
                g = (g & ~d) | u
                k |= d
            gen_b[b] = g
            kill_b[b] = k

            last_ins = insns[e - 1]
            m = last_ins.mnemonic
            if m.startswith("lock "):
                m = m[5:]
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                m = parts[1]

            if m in ("ret", "retn", "retf"):
                exit_mask_b[b] |= ret_live_out
            elif _is_noreturn_insn(last_ins):
                exit_mask_b[b] |= ALL_FLAGS
            elif m == "jmp":
                ops = last_ins.operands
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM:
                    tva = t.imm & 0xFFFFFFFF
                    if tva in addr_to_idx:
                        succs[b].append(idx_to_block[addr_to_idx[tva]])
                    else:
                        exit_mask_b[b] |= ext_target_live(tva)
                elif last_ins.address in self.jumptables:
                    for tv in sorted(set(self.jumptables[last_ins.address])):
                        if tv in addr_to_idx:
                            succs[b].append(idx_to_block[addr_to_idx[tv]])
                        else:
                            exit_mask_b[b] |= ext_target_live(tv)
                else:
                    exit_mask_b[b] |= ALL_FLAGS
            elif (m.startswith("j") and self._cond(m) is not None) or m in (
                "loop", "loope", "loopz", "loopne", "loopnz"
            ):
                nxt = last_ins.address + last_ins.size
                if e < n and insns[e].address == nxt:
                    succs[b].append(idx_to_block[e])
                elif nxt in addr_to_idx:
                    succs[b].append(idx_to_block[addr_to_idx[nxt]])
                else:
                    exit_mask_b[b] |= ext_target_live(nxt)
                ops = last_ins.operands
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM:
                    tva = t.imm & 0xFFFFFFFF
                    if tva in addr_to_idx:
                        succs[b].append(idx_to_block[addr_to_idx[tva]])
                    else:
                        exit_mask_b[b] |= ext_target_live(tva)
                else:
                    exit_mask_b[b] |= ALL_FLAGS
            else:
                nxt = last_ins.address + last_ins.size
                if e < n and insns[e].address == nxt:
                    succs[b].append(idx_to_block[e])
                elif nxt in addr_to_idx:
                    succs[b].append(idx_to_block[addr_to_idx[nxt]])
                else:
                    exit_mask_b[b] |= ext_target_live(nxt)

        live_in = [0] * num_b
        live_out = [0] * num_b
        changed = True
        while changed:
            changed = False
            for b in range(num_b - 1, -1, -1):
                lo = exit_mask_b[b]
                for sb in succs[b]:
                    lo |= live_in[sb]
                li = (lo & ~kill_b[b]) | gen_b[b]
                if lo != live_out[b] or li != live_in[b]:
                    live_out[b] = lo
                    live_in[b] = li
                    changed = True

        live_after = [ALL_FLAGS] * n
        for b in range(num_b):
            s = block_starts[b]
            e = block_starts[b + 1] if b + 1 < num_b else n
            live = live_out[b]
            for i in range(e - 1, s - 1, -1):
                live_after[i] = live
                u, d = effects[i]
                live = (live & ~d) | u

        if entry_va is not None and entry_va in addr_to_idx:
            return (live_after, live_in[idx_to_block[addr_to_idx[entry_va]]])
        if entry_va is not None and insns and insns[0].address != entry_va:
            return (live_after, ALL_FLAGS)
        return (live_after, live_in[0])

    # ---- Fused emission for comiss/ucomiss + lahf [+ test ah, imm] ----
    def _emit_lahf_fusion(self, insns, idx, fusion_info, live_after):
        kind, end_idx, imm, ah_dead = fusion_info
        ins0 = insns[idx]
        ops0 = ins0.operands
        wide = ins0.mnemonic.endswith("sd")
        rd_ = self._sd if wide else self._ss
        ctype = "double" if wide else "float"
        a_expr = rd_(ins0, ops0[0])
        b_expr = rd_(ins0, ops0[1])

        self.stat_lahf_fused += 1

        if kind == "pair":
            needed = live_after[idx] & ALL_FLAGS
            lines = [f"{{ {ctype} _a = {a_expr}, _b = {b_expr};"]
            lines.append(
                "  uint8_t _ah = (_a != _a || _b != _b) ? 0x47u : "
                "((_a == _b) ? 0x42u : ((_a < _b) ? 0x03u : 0x02u));"
            )
            lines.append("  SET8H(c->eax, _ah);")
            if needed & F_CF:
                lines.append("  c->cf = (_ah & 1u);")
            if needed & F_PF:
                lines.append("  c->pf = (_ah >> 2) & 1u;")
            if needed & F_ZF:
                lines.append("  c->zf = (_ah >> 6) & 1u;")
            if needed & F_OF:
                lines.append("  c->of = 0u;")
            if needed & F_SF:
                lines.append("  c->sf = 0u;")
            if needed & F_AF:
                lines.append("  c->af = 0u;")
            lines.append("}")
            if needed == 0:
                self.stat_dead_flags += 1
            elif (needed & (F_OF | F_SF | F_AF)) == 0:
                self.stat_minimal_flags += 1
            else:
                self.stat_full_flags += 1
            return lines

        # kind == "tri": comiss/ucomiss + lahf + test ah, imm
        needed = live_after[end_idx] & ALL_FLAGS
        af_clear = " c->af = 0u;" if (needed & F_AF) else ""
        needed_logic = needed & LOGIC_FLAGS
        ah_set = "" if ah_dead else (
            " uint8_t _ah = (_a != _a || _b != _b) ? 0x47u : "
            "((_a == _b) ? 0x42u : ((_a < _b) ? 0x03u : 0x02u)); SET8H(c->eax, _ah);"
        )

        if needed_logic == 0:
            self.stat_dead_flags += 1
            self.stat_dead_cmp_test += 1
            if ah_dead and not af_clear:
                return ["/* fused dead comiss+lahf+test */"]
            return [f"{{ {ctype} _a = {a_expr}, _b = {b_expr};{ah_set}{af_clear} }}"]

        # Direct IEEE-754 fold when only ZF or PF is live and imm bits are in {CF=0x01, PF=0x04, ZF=0x40}
        if (imm & 0x82) == 0 and (imm & ~0x45) == 0:
            if needed_logic == F_ZF and imm in (0x44, 0x41, 0x05, 0x40, 0x01, 0x04):
                cond = {
                    0x44: "(_a < _b || _a > _b)",
                    0x41: "(_a > _b)",
                    0x05: "(_a >= _b)",
                    0x40: "(_a < _b || _a > _b)",
                    0x01: "(_a >= _b)",
                    0x04: "(_a == _a && _b == _b)",
                }[imm]
                self.stat_minimal_flags += 1
                return [f"{{ {ctype} _a = {a_expr}, _b = {b_expr};{ah_set}{af_clear} c->zf = {cond}; }}"]
            if needed_logic == F_PF and imm in (0x44, 0x41, 0x05):
                cond = {
                    0x44: "!(_a == _b)",
                    0x41: "!(_a <= _b)",
                    0x05: "!(_a < _b)",
                }[imm]
                self.stat_minimal_flags += 1
                return [f"{{ {ctype} _a = {a_expr}, _b = {b_expr};{ah_set}{af_clear} c->pf = {cond}; }}"]

        # General fused test ah, imm
        lines = [f"{{ {ctype} _a = {a_expr}, _b = {b_expr};"]
        lines.append(
            "  uint8_t _ah = (_a != _a || _b != _b) ? 0x47u : "
            "((_a == _b) ? 0x42u : ((_a < _b) ? 0x03u : 0x02u));"
        )
        if not ah_dead:
            lines.append("  SET8H(c->eax, _ah);")
        if af_clear:
            lines.append("  c->af = 0u;")
        if needed_logic == F_ZF:
            self.stat_minimal_flags += 1
            lines.append(f"  flags_logic_zf(c, _ah & 0x{imm:02X}u, 1);")
        elif (needed_logic & ~(F_CF | F_ZF)) == 0:
            self.stat_minimal_flags += 1
            self.stat_logic_cf_zf += 1
            lines.append(f"  flags_logic_cf_zf(c, _ah & 0x{imm:02X}u, 1);")
        elif (needed_logic & F_PF) == 0:
            self.stat_minimal_flags += 1
            lines.append(f"  flags_logic_zsf(c, _ah & 0x{imm:02X}u, 1);")
        else:
            self.stat_full_flags += 1
            lines.append(f"  flags_logicz(c, _ah & 0x{imm:02X}u, 1);")
        lines.append("}")
        return lines

    # ---- Optimized single-eval memory RMW helpers ----
    def _mem_rmw_parts(self, insn, op):
        sz = op.size
        if sz not in (1, 2, 4):
            return None
        if self.seg_name(op) == "fs":
            off = self.seg_off(insn, op)
            r = {1: "FS_RD8(c, _a)", 2: "FS_RD16(c, _a)", 4: "FS_RD32(c, _a)"}[sz]
            w = {1: "FS_WR8(c, _a, {v});", 2: "FS_WR16(c, _a, {v});", 4: "FS_WR32(c, _a, {v});"}[sz]
            return (off, r, w)
        addr = self.addr_expr(insn, op)
        r = {1: "rd8(_a)", 2: "rd16(_a)", 4: "rd32(_a)"}[sz]
        w = {1: "wr8(_a, {v});", 2: "wr16(_a, {v});", 4: "wr32(_a, {v});"}[sz]
        return (addr, r, w)

    def _cast_sz(self, sz):
        return {1: "(uint8_t)", 2: "(uint16_t)", 4: "(uint32_t)"}[sz]

    def _emit_rmw(self, insn, d, val_from_a):
        if d.type == X86_OP_REG:
            rname = self.md.reg_name(d.reg)
            if rname not in R32 and rname not in R16 and rname not in R8L and rname not in R8H:
                return None
            a_expr = reg_read(rname)
            return [reg_write(rname, val_from_a(a_expr))]
        if d.type == X86_OP_MEM:
            parts = self._mem_rmw_parts(insn, d)
            if parts is None:
                return None
            addr, r_expr, w_fmt = parts
            val = val_from_a(r_expr)
            return [f"{{ uint32_t _a = {addr}; {w_fmt.format(v=val)} }}"]
        return None

    def translate_opt(self, insn, labels, live_after):
        m = insn.mnemonic
        ops = insn.operands

        if m.startswith("lock "):
            return self.translate(insn, labels)

        # ---- 1. cmp ----
        if m == "cmp" and len(ops) == 2 and ops[0].size in (1, 2, 4):
            needed = live_after & ALL_FLAGS
            if needed == 0:
                self.stat_dead_flags += 1
                self.stat_dead_cmp_test += 1
                return ["/* dead cmp */"]
            d, s = ops[0], ops[1]
            a = self._read_dst(insn, d)
            b = self.src(insn, s)
            sz = d.size
            if needed == F_ZF:
                self.stat_minimal_flags += 1
                return [f"flags_sub_zf(c, {a}, {b}, {sz});"]
            if (needed & ~(F_CF | F_ZF)) == 0:
                self.stat_minimal_flags += 1
                return [f"flags_sub_cf_zf(c, {a}, {b}, {sz});"]
            if (needed & (F_PF | F_AF)) == 0:
                self.stat_minimal_flags += 1
                return [f"flags_sub_no_pf(c, {a}, {b}, {sz});"]
            self.stat_full_flags += 1
            return [f"flags_sub(c, {a}, {b}, {sz});"]

        # ---- 2. test ----
        if m == "test" and len(ops) == 2 and ops[0].size in (1, 2, 4):
            needed = live_after & LOGIC_FLAGS
            if needed == 0:
                self.stat_dead_flags += 1
                self.stat_dead_cmp_test += 1
                return ["/* dead test */"]
            d, s = ops[0], ops[1]
            a = self._read_dst(insn, d)
            b = self.src(insn, s)
            sz = d.size
            if needed == F_ZF:
                self.stat_minimal_flags += 1
                return [f"flags_logic_zf(c, {a} & {b}, {sz});"]
            if (needed & ~(F_CF | F_ZF)) == 0:
                self.stat_minimal_flags += 1
                self.stat_logic_cf_zf += 1
                return [f"flags_logic_cf_zf(c, {a} & {b}, {sz});"]
            if (needed & F_PF) == 0:
                self.stat_minimal_flags += 1
                return [f"flags_logic_zsf(c, {a} & {b}, {sz});"]
            self.stat_full_flags += 1
            return [f"flags_logicz(c, {a} & {b}, {sz});"]

        # ---- 3. and / or / xor ----
        if m in ("and", "or", "xor") and len(ops) == 2 and ops[0].size in (1, 2, 4):
            d, s = ops[0], ops[1]
            sz = d.size
            needed = live_after & LOGIC_FLAGS
            cop = {"and": "&", "or": "|", "xor": "^"}[m]
            is_same_reg_xor = (
                m == "xor"
                and d.type == X86_OP_REG
                and s.type == X86_OP_REG
                and d.reg == s.reg
            )
            if needed == 0:
                if is_same_reg_xor:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32 or rname in R16 or rname in R8L or rname in R8H:
                        self.stat_dead_flags += 1
                        self.stat_zero_xor += 1
                        if rname in R32:
                            return [f"c->{rname} = 0u;"]
                        return [reg_write(rname, "0u")]
                b = self.src(insn, s)
                if d.type == X86_OP_REG:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32:
                        self.stat_dead_flags += 1
                        return [f"c->{rname} {cop}= (uint32_t)({b});"]
                cast = self._cast_sz(sz)
                emitted = self._emit_rmw(
                    insn, d, lambda a: f"{cast}((uint32_t)({a}) {cop} (uint32_t)({b}))"
                )
                if emitted is not None:
                    self.stat_dead_flags += 1
                    return emitted
            else:
                b = self.src(insn, s)
                if needed == F_ZF:
                    helper, stat_kind = "flags_logic_zf", "min"
                elif (needed & ~(F_CF | F_ZF)) == 0:
                    helper, stat_kind = "flags_logic_cf_zf", "min"
                    self.stat_logic_cf_zf += 1
                elif (needed & F_PF) == 0:
                    helper, stat_kind = "flags_logic_zsf", "min"
                else:
                    helper, stat_kind = "flags_logicz", "full"
                expr_fn = (
                    (lambda _a: f"{helper}(c, 0u, {sz})")
                    if is_same_reg_xor
                    else (lambda a: f"{helper}(c, {a} {cop} {b}, {sz})")
                )
                emitted = self._emit_rmw(insn, d, expr_fn)
                if emitted is not None:
                    if stat_kind == "min":
                        self.stat_minimal_flags += 1
                    else:
                        self.stat_full_flags += 1
                    return emitted

        # ---- 4. add / sub ----
        if m in ("add", "sub") and len(ops) == 2 and ops[0].size in (1, 2, 4):
            d, s = ops[0], ops[1]
            sz = d.size
            needed = live_after & ALL_FLAGS
            cop = "+" if m == "add" else "-"
            b = self.src(insn, s)
            if needed == 0:
                if d.type == X86_OP_REG:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32:
                        self.stat_dead_flags += 1
                        return [f"c->{rname} {cop}= (uint32_t)({b});"]
                cast = self._cast_sz(sz)
                emitted = self._emit_rmw(
                    insn, d, lambda a: f"{cast}((uint32_t)({a}) {cop} (uint32_t)({b}))"
                )
                if emitted is not None:
                    self.stat_dead_flags += 1
                    return emitted
            else:
                if m == "sub":
                    if needed == F_ZF:
                        helper, stat_kind = "flags_sub_zf", "min"
                    elif (needed & ~(F_CF | F_ZF)) == 0:
                        helper, stat_kind = "flags_sub_cf_zf", "min"
                    elif (needed & (F_PF | F_AF)) == 0:
                        helper, stat_kind = "flags_sub_no_pf", "min"
                    else:
                        helper, stat_kind = "flags_sub", "full"
                else:
                    if needed == F_ZF:
                        helper, stat_kind = "flags_add_zf", "min"
                    elif (needed & (F_PF | F_AF)) == 0:
                        helper, stat_kind = "flags_add_no_pf", "min"
                    else:
                        helper, stat_kind = "flags_add", "full"
                emitted = self._emit_rmw(insn, d, lambda a: f"{helper}(c, {a}, {b}, {sz})")
                if emitted is not None:
                    if stat_kind == "min":
                        self.stat_minimal_flags += 1
                    else:
                        self.stat_full_flags += 1
                    return emitted

        # ---- 5. inc / dec ----
        if m in ("inc", "dec") and len(ops) == 1 and ops[0].size in (1, 2, 4):
            d = ops[0]
            sz = d.size
            needed = live_after & INCDEC_FLAGS
            if needed == 0:
                if d.type == X86_OP_REG:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32:
                        self.stat_dead_flags += 1
                        return [f"c->{rname}{'++' if m == 'inc' else '--'};"]
                cast = self._cast_sz(sz)
                cop = "+" if m == "inc" else "-"
                emitted = self._emit_rmw(
                    insn, d, lambda a: f"{cast}((uint32_t)({a}) {cop} 1u)"
                )
                if emitted is not None:
                    self.stat_dead_flags += 1
                    return emitted
            else:
                if needed == F_ZF:
                    helper, stat_kind = f"flags_{m}_zf", "min"
                elif needed == F_SF:
                    helper, stat_kind = f"flags_{m}_sf", "min"
                elif (needed & (F_PF | F_AF)) == 0:
                    helper, stat_kind = f"flags_{m}_no_pf", "min"
                else:
                    helper, stat_kind = f"flags_{m}s", "full"
                emitted = self._emit_rmw(insn, d, lambda a: f"{helper}(c, {a}, {sz})")
                if emitted is not None:
                    if stat_kind == "min":
                        self.stat_minimal_flags += 1
                    else:
                        self.stat_full_flags += 1
                    return emitted

        # ---- 6. neg ----
        if m == "neg" and len(ops) == 1 and ops[0].size in (1, 2, 4):
            d = ops[0]
            sz = d.size
            needed = live_after & ALL_FLAGS
            if needed == 0:
                if d.type == X86_OP_REG:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32:
                        self.stat_dead_flags += 1
                        return [f"c->{rname} = 0u - c->{rname};"]
                cast = self._cast_sz(sz)
                emitted = self._emit_rmw(insn, d, lambda a: f"{cast}(0u - (uint32_t)({a}))")
                if emitted is not None:
                    self.stat_dead_flags += 1
                    return emitted
            else:
                if needed == F_ZF:
                    helper, stat_kind = "flags_sub_zf", "min"
                elif (needed & ~(F_CF | F_ZF)) == 0:
                    helper, stat_kind = "flags_sub_cf_zf", "min"
                elif (needed & (F_PF | F_AF)) == 0:
                    helper, stat_kind = "flags_sub_no_pf", "min"
                else:
                    helper, stat_kind = "flags_sub", "full"
                emitted = self._emit_rmw(insn, d, lambda a: f"{helper}(c, 0u, {a}, {sz})")
                if emitted is not None:
                    if stat_kind == "min":
                        self.stat_minimal_flags += 1
                    else:
                        self.stat_full_flags += 1
                    return emitted

        # ---- 7. shl / sal / shr / sar ----
        if m in ("shl", "sal", "shr", "sar") and len(ops) >= 1 and ops[0].size in (1, 2, 4):
            d = ops[0]
            sz = d.size
            needed = live_after & SHIFT_FLAGS
            if needed == 0:
                imm_cnt = None
                if len(ops) == 1:
                    imm_cnt = 1
                elif ops[1].type == X86_OP_IMM:
                    imm_cnt = ops[1].imm & 31
                if imm_cnt == 0:
                    self.stat_dead_flags += 1
                    return [f"/* {m} by 0 */"]
                if d.type == X86_OP_REG and imm_cnt is not None:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32:
                        self.stat_dead_flags += 1
                        if m in ("shl", "sal"):
                            return [f"c->{rname} <<= {imm_cnt}u;"]
                        if m == "shr":
                            return [f"c->{rname} >>= {imm_cnt}u;"]
                        return [f"c->{rname} = (uint32_t)((int32_t)c->{rname} >> {imm_cnt}u);"]
                cnt = f"{imm_cnt}u" if imm_cnt is not None else self.src(insn, ops[1])
                nf_fn = {"shl": "op_shl_nf", "sal": "op_shl_nf", "shr": "op_shr_nf", "sar": "op_sar_nf"}[m]
                emitted = self._emit_rmw(insn, d, lambda a: f"{nf_fn}({a}, {cnt}, {sz})")
                if emitted is not None:
                    self.stat_dead_flags += 1
                    return emitted
            else:
                self.stat_full_flags += 1
                return self.translate(insn, labels)

        if m in ("adc", "sbb"):
            self.stat_full_flags += 1

        return self.translate(insn, labels)

    def translate(self, insn, labels):
        m = insn.mnemonic
        ops = insn.operands
        ea = insn.address
        nxt = ea + insn.size

        if m == "pause":
            return ["op_pause();"]
        if m == "cpuid":
            return ["op_cpuid(c);"]
        if m in ("xlatb", "xlat"):
            return ["op_xlatb(c);"]
        if m == "aaa":
            return ["op_aaa(c);"]
        if m == "cld":
            return ["c->df = 0u;"]
        if m == "std":
            return ["c->df = 1u;"]

        if m == "stmxcsr":
            return [f"wr32({self.addr_expr(insn, ops[0])}, gta4_cpu_stmxcsr(c));"]
        if m == "ldmxcsr":
            return [f"gta4_cpu_ldmxcsr(c, rd32({self.addr_expr(insn, ops[0])}));"]

        # int 0x29 (__fastfail)
        if m == "int" and ops and ops[0].type == X86_OP_IMM:
            vec = ops[0].imm & 0xFF
            if vec == 0x29:
                return ["gta4_fastfail(c, c->ecx); return;"]
            if vec == 3:
                return ["/* int3 */"]

        # Indirect call / indirect tail-call jmp -> 16384-slot per-thread Inline Cache (GTA4_CALL_IC)
        if m == "call" and ops and ops[0].type != X86_OP_IMM:
            if not (ops[0].type == X86_OP_MEM and ops[0].size == 6):
                tgt = self._target(insn, ops[0])
                site_id = ((ea * 0x9E3779B1) >> 18) & 0x3FFF
                self.stat_icall_sites += 1
                return [f"{{ uint32_t _ct = {tgt}; push32(c, 0x{nxt:08X}u); GTA4_CALL_IC(c, 0x{site_id:04X}u, _ct); }}"]
        if m == "jmp" and ops and ops[0].type != X86_OP_IMM and ea not in self.jumptables:
            if not (ops[0].type == X86_OP_MEM and ops[0].size == 6):
                tgt = self._target(insn, ops[0])
                site_id = ((ea * 0x9E3779B1) >> 18) & 0x3FFF
                self.stat_icall_sites += 1
                return [f"{{ uint32_t _ct = {tgt}; GTA4_CALL_IC(c, 0x{site_id:04X}u, _ct); return; }}"]

        # Direction-flag-aware string instructions
        if not self.is_sse(insn):
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                return super().translate(insn, labels)
            if parts[0] in REP_PREFIXES or parts[0] in STRING_OPS:
                rep = parts[0] if len(parts) > 1 else None
                base = parts[1] if rep else parts[0]
                if len(base) >= 5 and base[-1] in ("b", "w", "d") and base[:-1] in (
                    "stos", "movs", "lods", "scas", "cmps"
                ):
                    esz = {"b": 1, "w": 2, "d": 4}[base[-1]]
                    wfn = {1: "wr8", 2: "wr16", 4: "wr32"}[esz]
                    rfn = {1: "rd8", 2: "rd16", 4: "rd32"}[esz]
                    areg = {1: "R8L(c->eax)", 2: "R16(c->eax)", 4: "c->eax"}[esz]
                    step = f"uint32_t _st = c->df ? (uint32_t)(-{esz}) : {esz}u;"

                    if base.startswith("stos"):
                        if rep:
                            return [f"rep_stos(c, {esz}u);"]
                        return [f"{{ {step} {wfn}(c->edi, {areg}); c->edi += _st; }}"]
                    if base.startswith("movs"):
                        if rep:
                            return [f"rep_movs(c, {esz}u);"]
                        return [f"{{ {step} {wfn}(c->edi, {rfn}(c->esi)); c->esi += _st; c->edi += _st; }}"]
                    if base.startswith("lods"):
                        if esz == 1:
                            ld = f"SET8L(c->eax, {rfn}(c->esi));"
                        elif esz == 2:
                            ld = f"SET16(c->eax, {rfn}(c->esi));"
                        else:
                            ld = f"c->eax = {rfn}(c->esi);"
                        body = f"{ld} c->esi += _st;"
                        if rep:
                            return [f"{{ {step} while (c->ecx) {{ {body} c->ecx--; }} }}"]
                        return [f"{{ {step} {body} }}"]
                    if base.startswith("scas"):
                        cmp_stmt = f"flags_sub(c, {areg}, {rfn}(c->edi), {esz}); c->edi += _st;"
                        if rep in ("repe", "repz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (!c->zf) break; }} }}"]
                        if rep in ("repne", "repnz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (c->zf) break; }} }}"]
                        return [f"{{ {step} {cmp_stmt} }}"]
                    if base.startswith("cmps"):
                        cmp_stmt = f"flags_sub(c, {rfn}(c->esi), {rfn}(c->edi), {esz}); c->esi += _st; c->edi += _st;"
                        if rep in ("repe", "repz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (!c->zf) break; }} }}"]
                        if rep in ("repne", "repnz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (c->zf) break; }} }}"]
                        return [f"{{ {step} {cmp_stmt} }}"]

        return super().translate(insn, labels)

    def resolve_jumptable(self, table_va):
        targets = []
        if not self.read_va:
            return targets
        for i in range(512):
            entry_va = table_va + 4 * i
            if self.reloc_vas and entry_va not in self.reloc_vas:
                break
            try:
                raw = self.read_va(entry_va, 4)
            except Exception:
                break
            if len(raw) < 4:
                break
            t = int.from_bytes(raw, "little")
            if self.in_code(t) and (not self.reloc_vas or t not in self.reloc_vas):
                targets.append(t)
            else:
                break
        return targets

    def disasm_function_blocks_ir(self, block_ranges, start, cfg_jts=None):
        """Disassemble a function from explicit CFG basic-block byte ranges."""
        insns = []
        for b_start, b_end in block_ranges:
            code = self.read_va(b_start, b_end - b_start)
            cur = b_start
            for ins in self.md.disasm(code, b_start):
                if ins.address >= b_end:
                    break
                insns.append(ins)
                cur = ins.address + ins.size

        end = max((b_end for _s, b_end in block_ranges), default=start)
        insn_addrs = {ins.address for ins in insns}
        labels = set()
        jumptables = {}

        if insns and insns[0].address != start and start in insn_addrs:
            labels.add(start)

        for k in range(len(insns) - 1):
            nxt = insns[k].address + insns[k].size
            if nxt != insns[k + 1].address and _can_fall_through(insns[k]) and nxt in insn_addrs:
                labels.add(nxt)

        for ins in insns:
            m = ins.mnemonic
            if m.startswith("j") or m in ("loop", "loopne", "loope", "loopz", "loopnz"):
                for op in ins.operands:
                    if op.type == X86_OP_IMM:
                        t = op.imm & 0xFFFFFFFF
                        if t in insn_addrs:
                            labels.add(t)
                    elif op.type == X86_OP_MEM and m == "jmp":
                        if cfg_jts and ins.address in cfg_jts:
                            tgts = cfg_jts[ins.address]
                        else:
                            d = op.mem.disp & 0xFFFFFFFF
                            tgts = self.resolve_jumptable(d) if (op.mem.index and op.mem.scale == 4 and self.in_image(d)) else []
                        if tgts:
                            jumptables[ins.address] = tgts
                            labels.update(t for t in tgts if t in insn_addrs)

        return insns, end, labels, jumptables

    def disasm_function_ir(self, code, start):
        jumptables = {}
        insns = list(self.md.disasm(code, start))
        end = start + len(code)

        if insns and self.read_va:
            tail = insns[-1].address + insns[-1].size
            if tail < end:
                try:
                    extra = self.read_va(tail, (end - tail) + 15)
                except Exception:
                    extra = b""
                for ins in self.md.disasm(extra, tail):
                    if ins.address >= end:
                        break
                    insns.append(ins)
                end = max(end, insns[-1].address + insns[-1].size)

        insn_addrs = {ins.address for ins in insns}
        labels = set()
        for ins in insns:
            if ins.mnemonic.startswith("j") or ins.mnemonic in (
                "loop", "loopne", "loope", "loopz", "loopnz"
            ):
                for op in ins.operands:
                    if op.type == X86_OP_IMM and (op.imm & 0xFFFFFFFF) in insn_addrs:
                        labels.add(op.imm & 0xFFFFFFFF)
                    elif op.type == X86_OP_MEM and ins.mnemonic == "jmp":
                        d = op.mem.disp & 0xFFFFFFFF
                        if op.mem.index and op.mem.scale == 4 and self.in_image(d):
                            tgts = self.resolve_jumptable(d)
                            if tgts:
                                jumptables[ins.address] = tgts
                                labels.update(t for t in tgts if t in insn_addrs)

        return insns, end, labels, jumptables

    def emit_function_ir(self, start, end, insns, labels, jumptables, ret_live_out=ALL_FLAGS):
        if start in CRT_DIRECT_OVERRIDES:
            return "\n".join([
                f"void L_{start:08X}(CPU * __restrict c)",
                "{",
                f"    {CRT_DIRECT_OVERRIDES[start]}(c);",
                "}",
            ])

        self.func_start, self.func_end = start, end
        self.jumptables = jumptables
        insn_addrs = {ins.address for ins in insns}
        labels = set(labels)
        if insns and insns[0].address != start and start in insn_addrs:
            labels.add(start)
        for k in range(len(insns) - 1):
            nxt = insns[k].address + insns[k].size
            if nxt != insns[k + 1].address and _can_fall_through(insns[k]) and nxt in insn_addrs:
                labels.add(nxt)

        fusions = self._find_lahf_fusions(insns, labels)
        live_after, _entry_live = self._analyze_flags(
            insns, labels, ret_live_out=ret_live_out, fusions=fusions, entry_va=start
        )

        fn_name = f"L_{start:08X}_orig" if start in NATIVE_DIRECT_OVERRIDES else f"L_{start:08X}"
        out = []
        out.append(f"void {fn_name}(CPU * __restrict c)")
        out.append("{")
        out.append("#if !defined(__aarch64__) || !defined(GTA4_LIFTED_FIXED_X28)")
        out.append("    uint8_t * const _gta4_m = g_gta4_mem_base;")
        out.append("    (void)_gta4_m;")
        out.append("#endif")

        if insns and insns[0].address != start:
            if start in insn_addrs:
                out.append(f"    goto L_{start:08X};")
            else:
                out.append(f"    dispatch_jmp(c, 0x{start:08X}u); return;")

        n = len(insns)
        i = 0
        while i < n:
            ins = insns[i]
            if ins.address in labels:
                out.append(f"L_{ins.address:08X}:")
            if i in fusions:
                f_info = fusions[i]
                end_idx = f_info[1]
                fused_lines = self._emit_lahf_fusion(insns, i, f_info, live_after)
                desc = " ; ".join(f"{insns[k].mnemonic} {insns[k].op_str}".strip() for k in range(i, end_idx + 1))
                for line in fused_lines:
                    out.append(f"    {line:<60} /* {ins.address:08X}: [fused] {desc} */")
                last_k = end_idx
                next_i = end_idx + 1
            else:
                for line in self.translate_opt(ins, labels, live_after[i]):
                    out.append(f"    {line:<60} /* {ins.address:08X}: {ins.mnemonic} {ins.op_str} */")
                last_k = i
                next_i = i + 1

            last_ins = insns[last_k]
            nxt = last_ins.address + last_ins.size
            if (next_i == n or nxt != insns[next_i].address) and _can_fall_through(last_ins):
                if nxt in insn_addrs:
                    out.append(f"    goto L_{nxt:08X};")
                else:
                    if next_i == n:
                        out.append("    /* extent ends mid-function: fall through */")
                    else:
                        out.append("    /* VA gap: fall through */")
                    out.append(f"    dispatch_jmp(c, 0x{nxt:08X}u); return;")

            i = next_i

        out.append("}")

        if start in NATIVE_DIRECT_OVERRIDES:
            ovr_fn = NATIVE_DIRECT_OVERRIDES[start]
            out.append(f"void L_{start:08X}(CPU * __restrict c)")
            out.append("{")
            out.append(f"    {ovr_fn}(c);")
            out.append("}")

        return "\n".join(out)

    def lift_function(self, code, start, ret_live_out=ALL_FLAGS):
        insns, end, labels, jumptables = self.disasm_function_ir(code, start)
        return self.emit_function_ir(start, end, insns, labels, jumptables, ret_live_out=ret_live_out)


def parse_relocs_and_iat(pe, image_base, image_size):
    import pefile
    reloc_vas = set()
    iat_vas = set()
    try:
        pe.parse_data_directories(
            directories=[
                pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"],
                pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"],
            ]
        )
        for br in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
            for e in br.entries:
                if e.type == 3:
                    reloc_vas.add((image_base + e.rva) & 0xFFFFFFFF)
        for entry in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
            for imp in getattr(entry, "imports", []):
                addr = getattr(imp, "address", 0)
                if addr:
                    va = addr if (image_base <= addr < image_base + image_size) else (image_base + addr)
                    iat_vas.add(va & 0xFFFFFFFF)
    except Exception as ex:
        print(f"[!] reloc/IAT parse failed: {ex}", file=sys.stderr)
    return reloc_vas, iat_vas


def scan_ir_targets_and_refs(lifter, insns, end, labels, jumptables, text_start, text_end):
    direct_targets = set()
    addr_refs = set()
    for ins in insns:
        m = ins.mnemonic
        if m.startswith("lock "):
            m = m[5:]
        parts = m.split()
        if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
            m = parts[1]
        ops = ins.operands
        nxt = ins.address + ins.size

        if m == "call" and ops and ops[0].type == X86_OP_IMM:
            tva = ops[0].imm & 0xFFFFFFFF
            if tva != nxt and text_start <= tva < text_end:
                direct_targets.add(tva)
            continue

        if m == "jmp":
            if ops and ops[0].type == X86_OP_IMM:
                tva = ops[0].imm & 0xFFFFFFFF
                if tva not in labels and text_start <= tva < text_end:
                    direct_targets.add(tva)
                continue
            if ins.address in jumptables:
                for tv in jumptables[ins.address]:
                    if tv not in labels and text_start <= tv < text_end:
                        direct_targets.add(tv)
                        addr_refs.add(tv)

        if (m.startswith("j") and lifter._cond(m) is not None) or m in (
            "loop", "loope", "loopz", "loopne", "loopnz"
        ):
            if ops and ops[0].type == X86_OP_IMM:
                tva = ops[0].imm & 0xFFFFFFFF
                if tva not in labels and text_start <= tva < text_end:
                    direct_targets.add(tva)
                continue

        for op_idx, op in enumerate(ops):
            if op.type == X86_OP_IMM:
                val = op.imm & 0xFFFFFFFF
                if text_start <= val < text_end:
                    enc = getattr(ins, "encoding", None)
                    io = getattr(enc, "imm_offset", 0) if enc else 0
                    if not lifter.reloc_vas or (io and ((ins.address + io) & 0xFFFFFFFF) in lifter.reloc_vas):
                        addr_refs.add(val)
            elif op.type == X86_OP_MEM:
                disp = op.mem.disp & 0xFFFFFFFF
                if text_start <= disp < text_end and lifter.disp_is_addr(ins, disp):
                    if m == "lea" or (op_idx == 0 and m in ("mov",)):
                        addr_refs.add(disp)

    if insns:
        last_ins = insns[-1]
        last = last_ins.mnemonic.split()[-1]
        if not _is_noreturn_insn(last_ins) and last != "jmp":
            nxt = last_ins.address + last_ins.size
            if text_start <= nxt < text_end:
                direct_targets.add(nxt)

    return (direct_targets | addr_refs), addr_refs


def collect_static_data_code_refs(pe, image_base, lifted_set, text_start, text_end):
    import struct
    refs = set()
    for sec in getattr(pe, "sections", []):
        sec_va = (image_base + sec.VirtualAddress) & 0xFFFFFFFF
        if text_start <= sec_va < text_end:
            continue
        raw = sec.get_data()
        n4 = len(raw) & ~3
        for (val,) in struct.iter_unpack("<I", raw[:n4]):
            if val in lifted_set:
                refs.add(val)
    return refs


def solve_interproc_eflags(lifter, ir_map, addr_taken_set, iat_slot_vas):
    """Whole-program monotone least-fixed-point inter-procedural EFLAGS analysis."""
    lifter.interproc_entry_live_in = None
    lifter.interproc_must_kill = None
    lifter.iat_slot_vas = iat_slot_vas

    fn_summaries = {}
    fwd_summaries = {}
    callers_of = collections.defaultdict(set)

    for fn_va, (insns, end, labels, jumptables) in ir_map.items():
        lifter.jumptables = jumptables
        n = len(insns)
        if n == 0:
            fn_summaries[fn_va] = (0, 0, False, [], [], [], [], [], [], [], [], (), ())
            fwd_summaries[fn_va] = (0, 0, False, [], [], [], [], [], [])
            continue

        fusions = lifter._find_lahf_fusions(insns, labels)
        effects = [lifter._insn_flag_effects(ins) for ins in insns]
        for i, f_info in fusions.items():
            if f_info[0] == "tri":
                effects[i] = (0, F_AF)
                effects[i + 1] = (0, 0)
                effects[i + 2] = (0, LOGIC_FLAGS)
            else:
                effects[i] = (0, ALL_FLAGS)
                effects[i + 1] = (0, 0)

        addr_to_idx = {ins.address: i for i, ins in enumerate(insns)}
        leaders = {0}
        for i, ins in enumerate(insns):
            if ins.address in labels:
                leaders.add(i)
            m = ins.mnemonic
            if m.startswith("lock "):
                m = m[5:]
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                m = parts[1]
            if (
                _is_noreturn_insn(ins)
                or m == "call"
                or m == "jmp"
                or (m.startswith("j") and lifter._cond(m) is not None)
                or m in ("loop", "loope", "loopz", "loopne", "loopnz")
            ):
                if i + 1 < n:
                    leaders.add(i + 1)
            if i + 1 < n and ins.address + ins.size != insns[i + 1].address:
                leaders.add(i + 1)

        block_starts = sorted(leaders)
        num_b = len(block_starts)
        idx_to_block = {s: b for b, s in enumerate(block_starts)}
        entry_in_addrs = fn_va in addr_to_idx
        entry_b = idx_to_block[addr_to_idx[fn_va]] if entry_in_addrs else 0

        pre_gen = [0] * num_b
        pre_kill = [0] * num_b
        full_gen = [0] * num_b
        full_kill = [0] * num_b
        succs = [[] for _ in range(num_b)]
        preds = [[] for _ in range(num_b)]
        static_exit = [0] * num_b
        is_ret = [False] * num_b
        has_plain_ext_exit = [False] * num_b
        dyn_call_tgt = [None] * num_b
        ext_tail_tgts = [[] for _ in range(num_b)]
        all_tail_callees = set()

        def add_ext_edge(b_idx, tva):
            if tva in CRT_DIRECT_OVERRIDES or tva in NATIVE_DIRECT_OVERRIDES:
                has_plain_ext_exit[b_idx] = True
                return
            if tva in ir_map:
                ext_tail_tgts[b_idx].append(tva)
                all_tail_callees.add(tva)
                callers_of[tva].add(fn_va)
            else:
                static_exit[b_idx] |= ALL_FLAGS
                has_plain_ext_exit[b_idx] = True

        for b in range(num_b):
            s = block_starts[b]
            e = block_starts[b + 1] if b + 1 < num_b else n

            pg = 0
            pk = 0
            for i in range(e - 2, s - 1, -1):
                u, d = effects[i]
                pg = (pg & ~d) | u
                pk |= d
            pre_gen[b] = pg
            pre_kill[b] = pk

            u_last, d_last = effects[e - 1]
            fg = u_last
            fk = d_last
            for i in range(e - 2, s - 1, -1):
                u, d = effects[i]
                fg = (fg & ~d) | u
                fk |= d
            full_gen[b] = fg
            full_kill[b] = fk

            last_ins = insns[e - 1]
            m = last_ins.mnemonic
            if m.startswith("lock "):
                m = m[5:]
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                m = parts[1]
            ops = last_ins.operands
            nxt = last_ins.address + last_ins.size

            if m in ("ret", "retn", "retf"):
                is_ret[b] = True
            elif _is_noreturn_insn(last_ins):
                static_exit[b] |= ALL_FLAGS
            elif m == "call":
                if e < n and insns[e].address == nxt:
                    succs[b].append(idx_to_block[e])
                elif nxt in addr_to_idx:
                    succs[b].append(idx_to_block[addr_to_idx[nxt]])
                else:
                    add_ext_edge(b, nxt)
                if ops and ops[0].type == X86_OP_IMM:
                    tva = ops[0].imm & 0xFFFFFFFF
                    if tva != nxt and tva not in CRT_DIRECT_OVERRIDES and tva not in NATIVE_DIRECT_OVERRIDES and tva in ir_map:
                        dyn_call_tgt[b] = tva
                        callers_of[tva].add(fn_va)
            elif m == "jmp":
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM:
                    tva = t.imm & 0xFFFFFFFF
                    if tva in addr_to_idx:
                        succs[b].append(idx_to_block[addr_to_idx[tva]])
                    else:
                        add_ext_edge(b, tva)
                elif last_ins.address in jumptables:
                    for tv in sorted(set(jumptables[last_ins.address])):
                        if tv in addr_to_idx:
                            succs[b].append(idx_to_block[addr_to_idx[tv]])
                        else:
                            add_ext_edge(b, tv)
                else:
                    static_exit[b] |= ALL_FLAGS
                    has_plain_ext_exit[b] = True
            elif (m.startswith("j") and lifter._cond(m) is not None) or m in (
                "loop", "loope", "loopz", "loopne", "loopnz"
            ):
                if e < n and insns[e].address == nxt:
                    succs[b].append(idx_to_block[e])
                elif nxt in addr_to_idx:
                    succs[b].append(idx_to_block[addr_to_idx[nxt]])
                else:
                    add_ext_edge(b, nxt)
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM:
                    tva = t.imm & 0xFFFFFFFF
                    if tva in addr_to_idx:
                        succs[b].append(idx_to_block[addr_to_idx[tva]])
                    else:
                        add_ext_edge(b, tva)
                else:
                    static_exit[b] |= ALL_FLAGS
                    has_plain_ext_exit[b] = True
            else:
                if e < n and insns[e].address == nxt:
                    succs[b].append(idx_to_block[e])
                elif nxt in addr_to_idx:
                    succs[b].append(idx_to_block[addr_to_idx[nxt]])
                else:
                    add_ext_edge(b, nxt)

            for sb in succs[b]:
                preds[sb].append(b)

        fn_summaries[fn_va] = (
            num_b, entry_b, entry_in_addrs, pre_gen, pre_kill, full_gen, full_kill,
            succs, static_exit, is_ret, dyn_call_tgt, ext_tail_tgts,
            tuple(all_tail_callees),
        )
        fwd_summaries[fn_va] = (
            num_b, entry_b, entry_in_addrs, preds, full_kill, is_ret, has_plain_ext_exit,
            dyn_call_tgt, ext_tail_tgts,
        )

    # Pass 1A: must_kill
    must_kill = {va: (0 if fwd_summaries[va][0] == 0 else ALL_FLAGS) for va in ir_map}
    mk_work = collections.deque(ir_map.keys())
    mk_in_q = set(ir_map.keys())

    while mk_work:
        fn_va = mk_work.popleft()
        mk_in_q.discard(fn_va)
        num_b, entry_b, entry_in_addrs, preds, full_kill, is_ret, has_plain_ext_exit, dyn_call_tgt, ext_tail_tgts = fwd_summaries[fn_va]
        if num_b == 0:
            continue
        if not entry_in_addrs:
            if must_kill[fn_va] != 0:
                must_kill[fn_va] = 0
                for caller in callers_of[fn_va]:
                    if caller not in mk_in_q:
                        mk_in_q.add(caller)
                        mk_work.append(caller)
            continue
        out_k = [ALL_FLAGS] * num_b
        reach = [False] * num_b
        reach[entry_b] = True
        chg = True
        while chg:
            chg = False
            for b in range(num_b):
                if b == entry_b:
                    in_k = 0
                else:
                    in_k = ALL_FLAGS
                    any_r = False
                    for pb in preds[b]:
                        if reach[pb]:
                            any_r = True
                            in_k &= out_k[pb]
                    if not any_r:
                        continue
                    if not reach[b]:
                        reach[b] = True
                        chg = True
                ctgt = dyn_call_tgt[b]
                bk = full_kill[b] | (must_kill[ctgt] if ctgt is not None else 0)
                nk = in_k | bk
                if nk != out_k[b]:
                    out_k[b] = nk
                    chg = True

        fn_mk = ALL_FLAGS
        for b in range(num_b):
            if not reach[b]:
                continue
            if is_ret[b] or has_plain_ext_exit[b]:
                fn_mk &= out_k[b]
            for et in ext_tail_tgts[b]:
                fn_mk &= (out_k[b] | must_kill[et])

        if fn_mk != must_kill[fn_va]:
            must_kill[fn_va] = fn_mk
            for caller in callers_of[fn_va]:
                if caller not in mk_in_q:
                    mk_in_q.add(caller)
                    mk_work.append(caller)

    # Pass 1B: entry_live_in & ret_live_out
    entry_live_in = {va: 0 for va in ir_map}
    ret_live_out = {va: (ALL_FLAGS if va in addr_taken_set else 0) for va in ir_map}

    worklist = collections.deque(ir_map.keys())
    in_queue = set(ir_map.keys())

    def enqueue(va):
        if va not in in_queue:
            in_queue.add(va)
            worklist.append(va)

    def eval_one(fn_va):
        (
            num_b, entry_b, entry_in_addrs, pre_gen, pre_kill, full_gen, full_kill,
            succs, static_exit, is_ret, dyn_call_tgt, ext_tail_tgts, tail_callees,
        ) = fn_summaries[fn_va]
        if num_b == 0:
            return False

        rlo = ret_live_out[fn_va]
        li_arr = [0] * num_b
        lo_arr = [0] * num_b
        changed_local = True
        while changed_local:
            changed_local = False
            for b in range(num_b - 1, -1, -1):
                lo = static_exit[b] | (rlo if is_ret[b] else 0)
                for sb in succs[b]:
                    lo |= li_arr[sb]
                for et in ext_tail_tgts[b]:
                    lo |= entry_live_in[et]
                ctgt = dyn_call_tgt[b]
                if ctgt is not None:
                    l_before = (lo & ~must_kill[ctgt]) | entry_live_in[ctgt]
                    li = (l_before & ~pre_kill[b]) | pre_gen[b]
                else:
                    li = (lo & ~full_kill[b]) | full_gen[b]
                if lo != lo_arr[b] or li != li_arr[b]:
                    lo_arr[b] = lo
                    li_arr[b] = li
                    changed_local = True

        mutated = False
        new_eli = li_arr[entry_b] if entry_in_addrs else ALL_FLAGS
        if new_eli != entry_live_in[fn_va]:
            entry_live_in[fn_va] = new_eli
            mutated = True
            for caller in callers_of[fn_va]:
                enqueue(caller)

        for b in range(num_b):
            ctgt = dyn_call_tgt[b]
            if ctgt is not None:
                need = lo_arr[b]
                if (ret_live_out[ctgt] | need) != ret_live_out[ctgt]:
                    ret_live_out[ctgt] |= need
                    mutated = True
                    enqueue(ctgt)

        if rlo:
            for tc in tail_callees:
                if (ret_live_out[tc] | rlo) != ret_live_out[tc]:
                    ret_live_out[tc] |= rlo
                    mutated = True
                    enqueue(tc)

        return mutated

    steps = 0
    while worklist:
        va = worklist.popleft()
        in_queue.discard(va)
        eval_one(va)
        steps += 1

    for va in ir_map:
        assert not eval_one(va), f"Inter-procedural EFLAGS fixed-point not converged at {va:#x}"

    lifter.interproc_entry_live_in = entry_live_in
    lifter.interproc_must_kill = must_kill
    return entry_live_in, ret_live_out, must_kill, steps


def _write_if_changed(path, text):
    """Write `text` to `path` only if its UTF-8 content changed, preserving mtime."""
    if os.path.isfile(path):
        try:
            with open(path, "r", encoding="utf-8") as f:
                if f.read() == text:
                    return False
        except OSError:
            pass
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    return True


def write_lifted_decls(out_dir, lifted_vas):
    decls_path = os.path.join(out_dir, "gta4_lifted_decls.h")
    lines = [
        "/* AUTO-GENERATED by tools/lift/gta4_lift.py - do not edit */",
        "#ifndef GTA4_LIFTED_DECLS_H",
        "#define GTA4_LIFTED_DECLS_H",
        '#include "cpu.h"',
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "",
        "/* Direct-callable native CRT & hot-path overrides */",
        "extern void gta4_crt_native_memmove(CPU *c);",
        "extern void gta4_crt_native_memset(CPU *c);",
    ]
    for va, fn in sorted(NATIVE_DIRECT_OVERRIDES.items()):
        lines.append(f"extern void {fn}(CPU *c);")
        lines.append(f"extern void L_{va:08X}_orig(CPU *c);")
    lines.append("")
    for va in lifted_vas:
        lines.append(f"extern void L_{va:08X}(CPU *c);")
    lines += [
        "",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "#endif /* GTA4_LIFTED_DECLS_H */",
        "",
    ]
    _write_if_changed(decls_path, "\n".join(lines))
    return decls_path


def write_lifted_table(out_dir, lifted_vas):
    table_path = os.path.join(out_dir, "gta4_lifted_table.c")
    lifted_set = set(lifted_vas)
    lines = [
        "/* AUTO-GENERATED by tools/lift/gta4_lift.py - do not edit */",
        '#include "cpu.h"',
        '#include "gta4_lifted_decls.h"',
        "",
        "/* Weak fallbacks for native overrides so standalone tests link cleanly */",
    ]
    for va, fn in sorted(NATIVE_DIRECT_OVERRIDES.items()):
        if va in lifted_set:
            lines.append(f'__attribute__((weak)) void {fn}(CPU *c) {{ L_{va:08X}_orig(c); }}')
    lines += [
        "",
        "typedef struct {",
        "    uint32_t va;",
        "    gta4_lifted_fn fn;",
        "} gta4_func_entry_t;",
        "",
        "const gta4_func_entry_t g_gta4_lifted_funcs[] = {",
    ]
    for va in lifted_vas:
        lines.append(f"    {{ 0x{va:08X}u, L_{va:08X} }},")
    lines += [
        "};",
        "",
        "const uint32_t g_gta4_lifted_count = "
        "(uint32_t)(sizeof(g_gta4_lifted_funcs) / sizeof(g_gta4_lifted_funcs[0]));",
        "",
    ]
    _write_if_changed(table_path, "\n".join(lines))
    return table_path


_LITERAL_DISPATCH_RE = re.compile(r"dispatch(?:_jmp)?\(c, 0x([0-9A-Fa-f]{6,8})u\)")
_ANY_DISPATCH_RE = re.compile(r"dispatch(?:_jmp)?\(c, ")
_ICALL_RE = re.compile(r"GTA4_CALL_IC\(c, ")


def devirtualize_chunk_text(text, lifted_set):
    direct_lifted = 0
    direct_ovr = 0
    remaining_literal = 0

    def repl(match):
        nonlocal direct_lifted, direct_ovr, remaining_literal
        va = int(match.group(1), 16)
        if va in CRT_DIRECT_OVERRIDES:
            direct_ovr += 1
            return f"{CRT_DIRECT_OVERRIDES[va]}(c)"
        if va in NATIVE_DIRECT_OVERRIDES and va in lifted_set:
            direct_ovr += 1
            return f"{NATIVE_DIRECT_OVERRIDES[va]}(c)"
        if va in lifted_set:
            direct_lifted += 1
            return f"L_{va:08X}(c)"
        remaining_literal += 1
        return match.group(0)

    new_text = _LITERAL_DISPATCH_RE.sub(repl, text)
    total_left = len(_ANY_DISPATCH_RE.findall(new_text))
    lit_left = len(_LITERAL_DISPATCH_RE.findall(new_text))
    remaining_indirect = total_left - lit_left
    icall_sites = len(_ICALL_RE.findall(new_text))
    return new_text, direct_lifted, direct_ovr, remaining_literal, remaining_indirect, icall_sites


def devirtualize_chunks(chunk_files, lifted_set):
    direct_lifted = 0
    direct_ovr = 0
    remaining_literal = 0
    remaining_indirect = 0
    icall_sites = 0

    for path in chunk_files:
        with open(path, "r", encoding="utf-8") as f:
            text = f.read()
        new_text, dl, do, rl, ri, ic = devirtualize_chunk_text(text, lifted_set)
        direct_lifted += dl
        direct_ovr += do
        remaining_literal += rl
        remaining_indirect += ri
        icall_sites += ic
        if new_text != text:
            with open(path, "w", encoding="utf-8", newline="\n") as f:
                f.write(new_text)

    return direct_lifted, direct_ovr, remaining_literal, remaining_indirect, icall_sites


def pack_weighted_chunks(ir_map, num_chunks=DEFAULT_NUM_CHUNKS):
    """Distribute functions across `num_chunks` buckets weighted by instruction count."""
    items = sorted(
        ((max(1, len(ir_map[va][0])), va) for va in ir_map),
        key=lambda x: (-x[0], x[1]),
    )
    bins = [(0, i, []) for i in range(num_chunks)]
    heapq.heapify(bins)
    for weight, va in items:
        cur_w, idx, lst = heapq.heappop(bins)
        lst.append(va)
        heapq.heappush(bins, (cur_w + weight, idx, lst))
    bins.sort(key=lambda x: x[1])
    return [sorted(lst) for _w, _idx, lst in bins]


def load_rtti_seeds(rtti_path, text_start, text_end):
    seeds = set()
    if not rtti_path or not os.path.isfile(rtti_path):
        return seeds
    with open(rtti_path, "r", encoding="utf-8") as f:
        data = json.load(f)
    if isinstance(data, dict) and "methods" in data:
        for item in data["methods"]:
            v = int(item, 16) if isinstance(item, str) else int(item)
            if text_start <= v < text_end:
                seeds.add(v)
    return seeds


def load_reloc_code_seeds(pe, image_base, reloc_vas, text_start, text_end):
    import struct
    seeds = set()
    for rva_va in reloc_vas:
        if not (text_start <= rva_va < text_end):
            try:
                raw = pe.get_data(rva_va - image_base, 4)
                if len(raw) == 4:
                    val = struct.unpack("<I", raw)[0]
                    if text_start <= val < text_end and val not in reloc_vas:
                        seeds.add(val)
            except Exception:
                pass
    return seeds


def _run_dce_fuzz_equivalence(lf):
    """Compile and execute 10,000+ randomized EFLAGS DCE & comiss/lahf checks
    against unoptimized translation via host Clang."""
    clang_bin = os.environ.get("GTA4_CLANG", "clang")
    rng = random.Random(0x47544134)

    # Catalog of diverse x86 instruction snippets testing arithmetic, shift, logic,
    # inc/dec, adc/sbb, lahf, ucomiss+lahf+test ah, and conditional branches.
    snippets_arith = [
        b"\x01\xd8",             # add eax, ebx
        b"\x29\xd8",             # sub eax, ebx
        b"\x39\xd8",             # cmp eax, ebx
        b"\x85\xd8",             # test eax, ebx
        b"\x21\xd8",             # and eax, ebx
        b"\x09\xd8",             # or eax, ebx
        b"\x31\xd8",             # xor eax, ebx
        b"\x31\xc9",             # xor ecx, ecx
        b"\x40",                 # inc eax
        b"\x48",                 # dec eax
        b"\x49",                 # dec ecx
        b"\xf7\xd8",             # neg eax
        b"\xc1\xe0\x03",         # shl eax, 3
        b"\xc1\xe8\x05",         # shr eax, 5
        b"\xc1\xf8\x02",         # sar eax, 2
        b"\xc1\xe2\x00",         # shl edx, 0 (preserves flags!)
        b"\xd3\xe2",             # shl edx, cl (may preserve flags!)
        b"\x11\xd8",             # adc eax, ebx
        b"\x19\xd8",             # sbb eax, ebx
        b"\x9f",                 # lahf
    ]
    snippets_consume = [
        (b"\x74\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # je +3; add edx,1; add edx,2
        (b"\x75\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # jne
        (b"\x77\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # ja
        (b"\x76\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # jbe
        (b"\x7c\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # jl
        (b"\x7d\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # jge
        (b"\x7e\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # jle
        (b"\x7f\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # jg
        (b"\x78\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # js
        (b"\x72\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # jb
        (b"\x70\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # jo
        (b"\x7a\x03\x83\xc2\x01", b"\x83\xc2\x02"),  # jp
        (b"\x0f\x94\xc1", b""),                      # sete cl
        (b"\x0f\x45\xc3", b""),                      # cmovne eax, ebx
    ]
    float_seqs = [
        b"\x0f\x2e\xc1\x9f\xf6\xc4\x44\x7a\x03\x83\xc0\x01\xc3",  # ucomiss xmm0,xmm1; lahf; test ah,0x44; jp
        b"\x0f\x2e\xc1\x9f\xf6\xc4\x44\x74\x03\x83\xc0\x01\xc3",  # ucomiss xmm0,xmm1; lahf; test ah,0x44; je
        b"\x0f\x2e\xc1\x9f\xf6\xc4\x41\x74\x03\x83\xc0\x01\xc3",  # test ah,0x41; je
        b"\x0f\x2e\xc1\x9f\xf6\xc4\x41\x7a\x03\x83\xc0\x01\xc3",  # test ah,0x41; jp
        b"\x0f\x2e\xc1\x9f\xf6\xc4\x05\x74\x03\x83\xc0\x01\xc3",  # test ah,0x05; je
        b"\x0f\x2e\xc1\x9f\xf6\xc4\x05\x7a\x03\x83\xc0\x01\xc3",  # test ah,0x05; jp
        b"\x0f\x2e\xc1\x9f\xf6\xc4\x40\x75\x03\x83\xc0\x01\xc3",  # test ah,0x40; jne
        b"\x0f\x2e\xc1\x9f\xf6\xc4\x01\x74\x03\x83\xc0\x01\xc3",  # test ah,0x01; je
        b"\x0f\x2e\xc1\x9f\xf6\xc4\x04\x74\x03\x83\xc0\x01\xc3",  # test ah,0x04; je
        b"\x66\x0f\x2f\xc1\x9f\xf6\xc4\x44\x7a\x03\x83\xc0\x01\xc3",  # comisd xmm0,xmm1; lahf; test ah,0x44; jp
    ]

    # Build 200 distinct randomized functions, then test 60 random inputs per function = 12,000 checks!
    num_funcs = 200
    c_parts = [
        '#include "cpu.h"',
        "#include <stdio.h>",
        "#include <math.h>",
        "uint8_t *g_gta4_mem_base = NULL;",
        "uint32_t g_image_delta = 0;",
        "void dispatch(CPU *c, uint32_t va) { (void)c; (void)va; }",
        "void dispatch_jmp(CPU *c, uint32_t va) { (void)c; (void)va; }",
        "void gta4_dispatch_ic_slow(CPU *c, uint32_t va, gta4_ic_slot_t *s) { (void)c; (void)va; (void)s; }",
        "void gta4_recomp_todo(uint32_t va, const char *t) { (void)va; (void)t; abort(); }",
        "void gta4_fastfail(CPU *c, uint32_t code) { (void)c; (void)code; abort(); }",
    ]

    for idx in range(num_funcs):
        if idx < len(float_seqs):
            code = float_seqs[idx]
        elif idx < len(float_seqs) + 30:
            code = rng.choice(snippets_arith) + rng.choice(float_seqs)
        else:
            body = b""
            for _ in range(rng.randint(2, 5)):
                body += rng.choice(snippets_arith)
            br, tail = rng.choice(snippets_consume)
            body += br + tail + rng.choice(snippets_arith) + b"\xc3"
            code = body

        va = 0x00D91000 + idx * 0x100
        insns, end, labels, jts = lf.disasm_function_ir(code, va)

        # Unoptimized emission (all flags preserved on every instruction)
        unopt_lines = [f"static void unopt_{idx}(CPU * __restrict c) {{"]
        for ins in insns:
            if ins.address in labels:
                unopt_lines.append(f"L_{ins.address:08X}:")
            for ln in lf.translate(ins, labels):
                unopt_lines.append(f"    {ln}")
        unopt_lines.append("}")
        c_parts.append("\n".join(unopt_lines))

        # Optimized emission (ret_live_out = ALL_FLAGS so return flags match identically)
        opt_code = lf.emit_function_ir(va, end, insns, labels, jts, ret_live_out=ALL_FLAGS)
        opt_code = opt_code.replace(f"void L_{va:08X}(CPU * __restrict c)", f"static void opt_{idx}(CPU * __restrict c)")
        c_parts.append(opt_code)

    c_parts.append("typedef void (*fn_t)(CPU *);")
    c_parts.append("static fn_t k_unopt[] = { " + ", ".join(f"unopt_{i}" for i in range(num_funcs)) + " };")
    c_parts.append("static fn_t k_opt[]   = { " + ", ".join(f"opt_{i}"   for i in range(num_funcs)) + " };")
    c_parts.append(f"""
int main(void) {{
    static const float fvals[] = {{ -3.5f, -0.0f, 0.0f, 1.0f, 3.5f, NAN, INFINITY, -INFINITY }};
    uint32_t seed = 0x12345678u;
    int checks = 0;
    for (int f = 0; f < {num_funcs}; ++f) {{
        for (int t = 0; t < 60; ++t) {{
            CPU a, b;
            memset(&a, 0, sizeof(a));
            seed = seed * 1664525u + 1013904223u; a.eax = seed;
            seed = seed * 1664525u + 1013904223u; a.ebx = seed;
            seed = seed * 1664525u + 1013904223u; a.ecx = (seed & 31u);
            seed = seed * 1664525u + 1013904223u; a.edx = seed;
            a.cf = t & 1u; a.zf = (t >> 1) & 1u; a.sf = (t >> 2) & 1u;
            a.of = (t >> 3) & 1u; a.pf = (t >> 4) & 1u; a.af = (t >> 5) & 1u;
            float f0 = fvals[(t) & 7];
            float f1 = fvals[(t >> 3) & 7];
            a.xmm[0].f32[0] = f0; a.xmm[1].f32[0] = f1;
            a.xmm[0].f64[0] = (double)f0; a.xmm[1].f64[0] = (double)f1;
            b = a;
            k_unopt[f](&a);
            k_opt[f](&b);
            if (a.eax != b.eax || a.ebx != b.ebx || a.ecx != b.ecx || a.edx != b.edx ||
                a.cf != b.cf || a.zf != b.zf || a.sf != b.sf || a.of != b.of ||
                a.pf != b.pf || a.af != b.af) {{
                fprintf(stderr, "DCE mismatch func=%d trial=%d!\\n", f, t);
                return 1;
            }}
            checks++;
        }}
    }}
    printf("[OK] EFLAGS DCE + comiss/lahf fuzz equivalence: %d/%d checks passed!\\n", checks, checks);
    return 0;
}}
""")

    with tempfile.TemporaryDirectory(prefix="gta4_dce_fuzz_") as td:
        c_path = os.path.join(td, "dce_fuzz.c")
        exe_path = os.path.join(td, "dce_fuzz")
        with open(c_path, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(c_parts))
        subprocess.run(
            [clang_bin, "-O1", "-std=c11", f"-I{REPO_ROOT / 'runtime' / 'core'}",
             "-Wno-unused-label", "-Wno-unused-variable", "-Wno-parentheses-equality", c_path, "-lm", "-o", exe_path],
            check=True,
        )
        res = subprocess.run([exe_path], capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(f"DCE fuzz failed (rc={res.returncode}): {res.stderr} {res.stdout}")
        print(res.stdout.strip())


def selftest():
    lf = GTA4Lifter(None, 0x00D90000, 0x01AEB000)

    def lift(code_bytes, va=0x00D91000):
        return lf.lift_function(code_bytes, va)

    # 1. All 10 new GTA IV instructions emit zero RECOMP_TODO
    #    palignr xmm3, xmm1, 8       (66 0F 3A 0F D9 08)
    #    movhlps xmm1, xmm4          (0F 12 CC)
    #    pcmpistri xmm0, xmm1, 0x40  (66 0F 3A 63 C1 40)
    #    cvttpd2dq xmm3, xmm3        (66 0F E6 DB)
    #    pmulld xmm0, xmm3           (66 0F 38 40 C3)
    #    addsubps xmm0, xmm1         (F2 0F D0 C1)
    #    pinsrb xmm0, esi, 0x0f      (66 0F 3A 20 C6 0F)
    #    rcpss xmm3, xmm5            (F3 0F 53 DD)
    #    roundps xmm0, xmm0, 0       (66 0F 3A 08 C0 00)
    #    int 0x29                    (CD 29)
    new_10 = (
        b"\x66\x0f\x3a\x0f\xd9\x08"
        b"\x0f\x12\xcc"
        b"\x66\x0f\x3a\x63\xc1\x40"
        b"\x66\x0f\xe6\xdb"
        b"\x66\x0f\x38\x40\xc3"
        b"\xf2\x0f\xd0\xc1"
        b"\x66\x0f\x3a\x20\xc6\x0f"
        b"\xf3\x0f\x53\xdd"
        b"\x66\x0f\x3a\x08\xc0\x00"
        b"\xcd\x29"
    )
    out = lift(new_10)
    assert "RECOMP_TODO" not in out, out
    assert "sse_palignr(&c->xmm[3], c->xmm[1], 0x08u);" in out, out
    assert "sse_movhlps(&c->xmm[1], c->xmm[4]);" in out, out
    assert "sse_pcmpistri(c, c->xmm[0], c->xmm[1], 0x40u);" in out, out
    assert "sse_cvttpd2dq(&c->xmm[3], c->xmm[3]);" in out, out
    assert "sse_pmulld(&c->xmm[0], c->xmm[3]);" in out, out
    assert "sse_addsubps(&c->xmm[0], c->xmm[1]);" in out, out
    assert "sse_pinsrb(&c->xmm[0], (uint32_t)(c->esi), 0x0Fu);" in out, out
    assert "sse_rcpss(&c->xmm[3], c->xmm[5]);" in out, out
    assert "sse_roundps(&c->xmm[0], c->xmm[0], 0x00u);" in out, out
    assert "gta4_fastfail(c, c->ecx); return;" in out, out

    # 2. comiss/ucomiss + lahf + test ah, 0x44 + jp fusion
    #    ucomiss xmm0, xmm1 (0F 2E C1); lahf (9F); test ah, 0x44 (F6 C4 44); jp +3 (7A 03); add eax, 1; add ecx, 1; ret
    fused_code = b"\x0f\x2e\xc1\x9f\xf6\xc4\x44\x7a\x03\x83\xc0\x01\x83\xc1\x01\xc3"
    out = lift(fused_code)
    assert "c->pf = !(_a == _b);" in out, out
    assert "sse_compare" not in out, out

    # 3. Indirect call uses GTA4_CALL_IC 16384-slot inline cache
    #    call dword ptr [eax + 0x10] (FF 50 10); ret (C3)
    assert len(NATIVE_DIRECT_OVERRIDES) == 120, len(NATIVE_DIRECT_OVERRIDES)
    out = lift(b"\xff\x50\x10\xc3")
    assert "GTA4_CALL_IC(c, " in out, out

    # 3a. stmxcsr / ldmxcsr emit gta4_cpu_stmxcsr / gta4_cpu_ldmxcsr
    out_mx = lift(b"\x0f\xae\x5c\x24\x0c\x0f\xae\x54\x24\x0c\xc3")
    assert "gta4_cpu_stmxcsr(c)" in out_mx, out_mx
    assert "gta4_cpu_ldmxcsr(c, rd32(" in out_mx, out_mx

    # 3b. movhps / movhpd must load/store high 64 bits (u64[1]), never u64[0]
    out_mh = lift(b"\x0f\x16\x19\x0f\x17\x06\xc3")  # movhps xmm3, [ecx]; movhps [esi], xmm0; ret
    assert "c->xmm[3].u64[1] = rd64(" in out_mh, out_mh
    assert ", c->xmm[0].u64[1]);" in out_mh, out_mh
    assert ".u64[0]" not in out_mh, out_mh

    # 4. Non-contiguous CFG, entry jump, internal VA-gap fallthrough, flags & fusion guards
    _run_noncontig_cfg_selftests()

    # 5. Inter-procedural two-pass EFLAGS DCE + 12,000 randomized execution equivalence checks
    _run_dce_fuzz_equivalence(lf)
    print("[OK] gta4_lift.py selftest: all 10 new opcodes, comiss+lahf fusion, IC, non-contiguous CFG & 12,000 DCE checks passed!")


def _run_noncontig_cfg_selftests():
    import struct

    mem_pages = {}

    def put_bytes(va, data):
        for off, b in enumerate(data):
            mem_pages[va + off] = b

    def mock_read_va(va, n):
        return bytes(mem_pages.get(va + i, 0xCC) for i in range(n))

    lf = GTA4Lifter(None, 0x00D90000, 0x01AEB000, read_va=mock_read_va)

    # Case A: Non-contiguous entry (L_017F7510-style: lower-VA tail block precedes entry VA)
    # 0x00D92000: mov eax, ecx (89 C8); add eax, 0x10 (83 C0 10); ret (C3)
    # 0x00D93000 (start): mov ecx, 0x1234 (B9 34 12 00 00); jmp 0x00D92000 (E9 ...)
    put_bytes(0x00D92000, b"\x89\xc8\x83\xc0\x10\xc3")
    jmp_rel = (0x00D92000 - (0x00D93005 + 5)) & 0xFFFFFFFF
    put_bytes(0x00D93000, b"\xb9\x34\x12\x00\x00\xe9" + struct.pack("<I", jmp_rel))

    insns_a, end_a, labels_a, jts_a = lf.disasm_function_blocks_ir(
        [(0x00D92000, 0x00D92006), (0x00D93000, 0x00D9300A)], 0x00D93000
    )
    assert 0x00D93000 in labels_a and 0x00D92000 in labels_a, labels_a
    c_a = lf.emit_function_ir(0x00D93000, end_a, insns_a, labels_a, jts_a, ret_live_out=0)
    top_part = c_a.split("L_00D92000:")[0]
    assert "goto L_00D93000;" in top_part, c_a

    # Case A2: Entry VA missing from insn_addrs -> dispatch_jmp(c, start)
    c_a2 = lf.emit_function_ir(0x00D93500, end_a, insns_a, labels_a, jts_a, ret_live_out=0)
    assert "dispatch_jmp(c, 0x00D93500u); return;" in c_a2.split("L_00D92000:")[0], c_a2

    # Case B: Internal VA-gap fall-through where nxt is NOT in insn_addrs (je across VA gap)
    # 0x00D94000 (start): cmp eax, 1 (83 F8 01); je 0x00D94030 (74 2B) -> nxt=0x00D94005 (gap!)
    # 0x00D94010 (unrelated higher-VA block): mov eax, 0xDEAD (B8 AD DE 00 00); ret (C3)
    # 0x00D94030: mov eax, 0xBEEF (B8 EF BE 00 00); ret (C3)
    put_bytes(0x00D94000, b"\x83\xf8\x01\x74\x2b")
    put_bytes(0x00D94010, b"\xb8\xad\xde\x00\x00\xc3")
    put_bytes(0x00D94030, b"\xb8\xef\xbe\x00\x00\xc3")
    insns_b, end_b, labels_b, jts_b = lf.disasm_function_blocks_ir(
        [(0x00D94000, 0x00D94005), (0x00D94010, 0x00D94016), (0x00D94030, 0x00D94036)],
        0x00D94000,
    )
    c_b = lf.emit_function_ir(0x00D94000, end_b, insns_b, labels_b, jts_b, ret_live_out=0)
    assert "dispatch_jmp(c, 0x00D94005u); return;" in c_b, c_b

    # Case C: Internal VA-gap fall-through where nxt IS in insn_addrs (out-of-order block + EFLAGS liveness)
    # 0x00D95000 (start): cmp eax, 7 (83 F8 07) -> nxt=0x00D95003 (in insn_addrs at block 2!)
    # 0x00D95100 (block 1, unrelated): xor ecx, ecx (31 C9); ret (C3) -> kills flags if misconnected!
    # 0x00D95003 (block 2): je 0x00D95200 (0F 84 ...); mov eax, 2 (B8 02 00 00 00); ret (C3)
    # 0x00D95200 (block 3): mov eax, 1 (B8 01 00 00 00); ret (C3)
    put_bytes(0x00D95000, b"\x83\xf8\x07")
    put_bytes(0x00D95100, b"\x31\xc9\xc3")
    je_rel = (0x00D95200 - (0x00D95003 + 6)) & 0xFFFFFFFF
    put_bytes(0x00D95003, b"\x0f\x84" + struct.pack("<I", je_rel) + b"\xb8\x02\x00\x00\x00\xc3")
    put_bytes(0x00D95200, b"\xb8\x01\x00\x00\x00\xc3")
    insns_c, end_c, labels_c, jts_c = lf.disasm_function_blocks_ir(
        [(0x00D95000, 0x00D95003), (0x00D95100, 0x00D95103), (0x00D95003, 0x00D9500F), (0x00D95200, 0x00D95206)],
        0x00D95000,
    )
    assert 0x00D95003 in labels_c, labels_c
    c_c = lf.emit_function_ir(0x00D95000, end_c, insns_c, labels_c, jts_c, ret_live_out=0)
    assert "goto L_00D95003;" in c_c, c_c
    assert "/* dead cmp */" not in c_c, c_c
    assert "flags_sub_zf(c, c->eax, 0x7u, 4);" in c_c, c_c

    # Case D: _find_lahf_fusions must NOT fuse across VA gaps (pair or tri)
    put_bytes(0x00D96000, b"\x0f\x2e\xc1")         # ucomiss xmm0, xmm1 (size 3)
    put_bytes(0x00D96020, b"\x9f\xf6\xc4\x44\xc3") # lahf; test ah, 0x44; ret (gap before lahf)
    insns_d1, _, labels_d1, _ = lf.disasm_function_blocks_ir(
        [(0x00D96000, 0x00D96003), (0x00D96020, 0x00D96025)], 0x00D96000
    )
    assert lf._find_lahf_fusions(insns_d1, labels_d1) == {}

    put_bytes(0x00D96100, b"\x0f\x2e\xc1\x9f")     # ucomiss + lahf contiguous
    put_bytes(0x00D96120, b"\xf6\xc4\x44\xc3")     # test ah, 0x44 after gap
    insns_d2, _, labels_d2, _ = lf.disasm_function_blocks_ir(
        [(0x00D96100, 0x00D96104), (0x00D96120, 0x00D96124)], 0x00D96100
    )
    fusions_d2 = lf._find_lahf_fusions(insns_d2, labels_d2)
    assert fusions_d2 == {0: ("pair", 1, None, False)}, fusions_d2

    # Case E: solve_interproc_eflags uses true entry block (not block 0)
    # 0x00D97000 (block 0): xor eax, eax; ret (kills all flags)
    # 0x00D97100 (entry): je 0x00D97000; mov eax, 1; ret (reads ZF at entry!)
    put_bytes(0x00D97000, b"\x31\xc0\xc3")
    je_rel_e = (0x00D97000 - (0x00D97100 + 6)) & 0xFFFFFFFF
    put_bytes(0x00D97100, b"\x0f\x84" + struct.pack("<I", je_rel_e) + b"\xb8\x01\x00\x00\x00\xc3")
    ir_e = lf.disasm_function_blocks_ir(
        [(0x00D97000, 0x00D97003), (0x00D97100, 0x00D9710C)], 0x00D97100
    )
    eli_e, _, _, _ = solve_interproc_eflags(lf, {0x00D97100: ir_e}, set(), set())
    assert (eli_e[0x00D97100] & F_ZF) != 0, f"expected F_ZF live at entry, got {eli_e[0x00D97100]}"

    # Compile & execute Cases A, B, C via host Clang to verify runtime behavior
    clang_bin = os.environ.get("GTA4_CLANG", "clang")
    harness = "\n".join([
        '#include "cpu.h"',
        "#include <assert.h>",
        "#include <stdio.h>",
        "uint8_t *g_gta4_mem_base = NULL;",
        "uint32_t g_image_delta = 0;",
        "static uint32_t g_last_disp = 0;",
        "void dispatch(CPU *c, uint32_t va) { (void)c; g_last_disp = va; }",
        "void dispatch_jmp(CPU *c, uint32_t va) { g_last_disp = va; c->edx = 0xCAFEBABEu; }",
        "void gta4_dispatch_ic_slow(CPU *c, uint32_t va, gta4_ic_slot_t *s) { (void)c; (void)va; (void)s; }",
        "void gta4_recomp_todo(uint32_t va, const char *t) { (void)va; (void)t; abort(); }",
        "void gta4_fastfail(CPU *c, uint32_t code) { (void)c; (void)code; abort(); }",
        c_a,
        c_b,
        c_c,
        """
int main(void) {
    CPU c;
    memset(&c, 0, sizeof(c));
    c.ecx = 0x99999999u;
    L_00D93000(&c);
    assert(c.eax == 0x1244u);

    memset(&c, 0, sizeof(c));
    c.eax = 1u;
    g_last_disp = 0u;
    L_00D94000(&c);
    assert(c.eax == 0xBEEFu && g_last_disp == 0u);

    memset(&c, 0, sizeof(c));
    c.eax = 2u;
    g_last_disp = 0u;
    L_00D94000(&c);
    assert(g_last_disp == 0x00D94005u && c.edx == 0xCAFEBABEu && c.eax == 2u);

    memset(&c, 0, sizeof(c));
    c.eax = 7u;
    L_00D95000(&c);
    assert(c.eax == 1u);

    memset(&c, 0, sizeof(c));
    c.eax = 8u;
    L_00D95000(&c);
    assert(c.eax == 2u);
    printf("[OK] non-contiguous CFG & VA-gap selftest passed!\\n");
    return 0;
}
""",
    ])
    with tempfile.TemporaryDirectory(prefix="gta4_noncontig_") as td:
        c_path = os.path.join(td, "noncontig_test.c")
        exe_path = os.path.join(td, "noncontig_test")
        with open(c_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(harness)
        subprocess.run(
            [clang_bin, "-O1", "-std=c11", f"-I{REPO_ROOT / 'runtime' / 'core'}",
             "-Wno-unused-label", "-Wno-unused-variable", "-Wno-parentheses-equality", c_path, "-o", exe_path],
            check=True,
        )
        res = subprocess.run([exe_path], capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(f"Non-contiguous CFG selftest failed (rc={res.returncode}): {res.stderr} {res.stdout}")
        print(res.stdout.strip())


def estimate_span(md, read_va, va, text_end, reloc_vas, lifted_set, max_bytes=4096):
    """Estimate a safe contiguous code span for a newly discovered closure entry VA."""
    avail = min(max_bytes, text_end - va)
    if avail <= 0:
        return 0
    raw = read_va(va, avail)
    if not raw:
        return 0
    far = va
    end = va
    terminators = {"ret", "retn", "retf", "jmp", "int3", "ud2"}
    for ins in md.disasm(raw, va):
        if ins.address in reloc_vas:
            break
        if ins.address != va and ins.address in lifted_set:
            break
        end = ins.address + ins.size
        if ins.mnemonic.startswith("j") and ins.operands and ins.operands[0].type == 2:
            dst = ins.operands[0].imm & 0xFFFFFFFF
            if va < dst < min(va + 2048, text_end) and dst > far:
                far = dst
        if (ins.mnemonic in terminators or _is_noreturn_insn(ins)) and end > far:
            break
    return max(1, end - va)


def main():
    if "--selftest" in sys.argv:
        selftest()
        return

    import pefile

    ap = argparse.ArgumentParser(description="Chunked x86-32 -> C lifter for GTAIV.exe")
    ap.add_argument("--pe", default=DEFAULT_PE, help="Path to GTAIV.exe")
    ap.add_argument("--funcs", default=DEFAULT_FUNCS, help="Path to GTAIV_funcs.txt")
    ap.add_argument("--cfg", default=DEFAULT_CFG, help="Path to GTAIV_cfg.json")
    ap.add_argument("--rtti-seeds", default=DEFAULT_RTTI, help="Path to rtti_seeds.json")
    ap.add_argument("--out-dir", default=DEFAULT_OUT_DIR, help="Output directory for chunked .c files")
    ap.add_argument("--num-chunks", type=int, default=DEFAULT_NUM_CHUNKS, help="Number of instruction-weighted C chunks")
    ap.add_argument("--text-start", type=lambda x: int(x, 0), default=DEFAULT_TEXT_START)
    ap.add_argument("--text-end", type=lambda x: int(x, 0), default=DEFAULT_TEXT_END)
    args = ap.parse_args()

    pe = pefile.PE(args.pe, fast_load=True)
    image_base = pe.OPTIONAL_HEADER.ImageBase
    image_size = pe.OPTIONAL_HEADER.SizeOfImage
    crt_entry_va = 0x0178922B
    lift32_cpu.IMAGE_BASE = image_base

    text_raw = pe.get_data(args.text_start - image_base, args.text_end - args.text_start)
    text_lo = args.text_start
    text_hi = args.text_end

    def read_va(va, n):
        if text_lo <= va < text_hi:
            off = va - text_lo
            return text_raw[off : off + n]
        return pe.get_data(va - image_base, n)

    reloc_vas, iat_slot_vas = parse_relocs_and_iat(pe, image_base, image_size)
    print(
        f"[*] PE: ImageBase={image_base:#x} SizeOfImage={image_size:#x} "
        f"CRT_EP={crt_entry_va:#x} relocs={len(reloc_vas)} iat_slots={len(iat_slot_vas)}",
        file=sys.stderr,
    )

    cfg_funcs = None
    if args.cfg and os.path.isfile(args.cfg):
        with open(args.cfg, "r", encoding="utf-8") as f:
            cfg_data = json.load(f)
        cfg_funcs = cfg_data.get("functions", {})
        print(f"[*] Loaded CFG: {len(cfg_funcs):,} functions from {args.cfg}", file=sys.stderr)

    all_bounds = load_bounds(args.funcs)
    targets = sorted(va for va in all_bounds if args.text_start <= va < args.text_end)

    os.makedirs(args.out_dir, exist_ok=True)

    lifter = GTA4Lifter(args.pe, image_base, image_size, read_va)
    lifter.reloc_vas = reloc_vas
    lifter.iat_slot_vas = iat_slot_vas
    lifter.code_lo = args.text_start
    lifter.code_hi = args.text_end

    ir_map = {}
    lifted_set = set()
    pending_targets = set()
    code_addr_refs = set()

    for va in targets:
        if va in CRT_DIRECT_OVERRIDES:
            ir_map[va] = ([], va, set(), {})
            lifted_set.add(va)
            continue

        cfg_entry = cfg_funcs.get(f"0x{va:08X}") if cfg_funcs else None
        if cfg_entry is not None:
            blocks = [(int(s, 16), int(e, 16)) for s, e in cfg_entry["blocks"]]
            cfg_jts = {
                int(jva, 16): [int(t, 16) for t in jinfo["targets"]]
                for jva, jinfo in cfg_entry.get("jumptables", {}).items()
            }
            ir = lifter.disasm_function_blocks_ir(blocks, va, cfg_jts=cfg_jts)
        else:
            size = all_bounds[va]
            if not size:
                continue
            code = read_va(va, size)
            ir = lifter.disasm_function_ir(code, va)

        ir_map[va] = ir
        lifted_set.add(va)
        found_tgts, arefs = scan_ir_targets_and_refs(
            lifter, ir[0], ir[1], ir[2], ir[3], args.text_start, args.text_end
        )
        pending_targets |= found_tgts
        code_addr_refs |= arefs

    rtti_seeds = load_rtti_seeds(args.rtti_seeds, args.text_start, args.text_end)
    reloc_seeds = load_reloc_code_seeds(pe, image_base, reloc_vas, args.text_start, args.text_end)
    pending_targets |= rtti_seeds | reloc_seeds
    pending_targets -= lifted_set
    # Exclude reloc table slots inside .text (e.g., inline jump-table entries)
    pending_targets -= reloc_vas

    closure_round = 0
    while pending_targets and closure_round < 12:
        closure_round += 1
        round_vas = sorted(pending_targets)
        pending_targets = set()
        print(
            f"[*] Closure round {closure_round}: lifting {len(round_vas)} additional reachable targets",
            file=sys.stderr,
        )
        for va in round_vas:
            if va in lifted_set or va in reloc_vas:
                continue
            if va in CRT_DIRECT_OVERRIDES:
                ir_map[va] = ([], va, set(), {})
                lifted_set.add(va)
                continue
            span = estimate_span(lifter.md, read_va, va, args.text_end, reloc_vas, lifted_set)
            if not span:
                continue
            code = read_va(va, span)
            ir = lifter.disasm_function_ir(code, va)
            ir_map[va] = ir
            lifted_set.add(va)
            found_tgts, arefs = scan_ir_targets_and_refs(
                lifter, ir[0], ir[1], ir[2], ir[3], args.text_start, args.text_end
            )
            pending_targets |= (found_tgts - lifted_set - reloc_vas)
            code_addr_refs |= arefs

    # Whole-program Inter-Procedural EFLAGS Liveness
    static_data_refs = collect_static_data_code_refs(
        pe, image_base, lifted_set, args.text_start, args.text_end
    )
    addr_taken_set = (
        ({crt_entry_va} | rtti_seeds | reloc_seeds | static_data_refs | code_addr_refs) & lifted_set
    )
    entry_live_in, ret_live_out, must_kill, ip_steps = solve_interproc_eflags(
        lifter, ir_map, addr_taken_set, iat_slot_vas
    )
    nonzero_eli = sum(1 for v in entry_live_in.values() if v != 0)
    zero_rlo = sum(1 for v in ret_live_out.values() if v == 0)
    print(
        f"[*] Inter-procedural EFLAGS solved ({ip_steps:,} evals): "
        f"addr_taken={len(addr_taken_set):,}, "
        f"entry_reads_flags={nonzero_eli:,}/{len(ir_map):,}, "
        f"ret_dead_all_flags={zero_rlo:,}/{len(ir_map):,}",
        file=sys.stderr,
    )

    # Instruction-weighted 256-chunk packing
    num_chunks = max(1, args.num_chunks)
    chunk_bins = pack_weighted_chunks(ir_map, num_chunks=num_chunks)
    lifted_vas = sorted(lifted_set)

    decls_path = write_lifted_decls(args.out_dir, lifted_vas)
    table_path = write_lifted_table(args.out_dir, lifted_vas)

    todo_counts = collections.Counter()
    total_todos = 0
    total_lines = 0
    chunk_files = []
    chunks_written = 0
    direct_lifted = 0
    direct_ovr = 0
    rem_literal = 0
    rem_indirect = 0
    icall_sites = 0

    for chunk_idx, chunk_vas in enumerate(chunk_bins):
        parts = [
            "/* AUTO-GENERATED by tools/lift/gta4_lift.py - do not edit */",
            "#define GTA4_USE_LOCAL_MEM 1",
            '#include "cpu.h"',
            '#include "cpu_fpu_ext.h"',
            '#include "gta4_lifted_decls.h"',
            "",
        ]
        for va in chunk_vas:
            insns, end, labels, jumptables = ir_map[va]
            body = lifter.emit_function_ir(
                va, end, insns, labels, jumptables, ret_live_out=ret_live_out[va]
            )
            if "RECOMP_TODO" in body:
                for line in body.splitlines():
                    if "RECOMP_TODO(" in line:
                        total_todos += 1
                        todo_counts[line.strip()] += 1
            parts.append(body)
            parts.append("")

        chunk_text = "\n".join(parts)
        chunk_text, dl, do, rl, ri, ic = devirtualize_chunk_text(chunk_text, lifted_set)
        direct_lifted += dl
        direct_ovr += do
        rem_literal += rl
        rem_indirect += ri
        icall_sites += ic
        total_lines += chunk_text.count("\n") + 1
        chunk_path = os.path.join(args.out_dir, f"gta4_chunk_{chunk_idx:03d}.c")
        if _write_if_changed(chunk_path, chunk_text):
            chunks_written += 1
        chunk_files.append(chunk_path)

        if (chunk_idx + 1) % 32 == 0 or (chunk_idx + 1) == len(chunk_bins):
            print(f"[+] emitted {chunk_idx + 1}/{len(chunk_bins)} chunks", file=sys.stderr)

    expected_chunks = set(chunk_files)
    for stale in glob.glob(os.path.join(args.out_dir, "gta4_chunk_*.c")):
        if stale not in expected_chunks:
            os.remove(stale)

    total_flag_ops = lifter.stat_dead_flags + lifter.stat_minimal_flags + lifter.stat_full_flags
    print(
        f"[*] Done: {len(lifted_vas):,} functions across {len(chunk_files)} weighted chunks "
        f"({chunks_written} updated on disk, {total_lines:,} lines) + {os.path.basename(decls_path)} + {os.path.basename(table_path)}",
        file=sys.stderr,
    )
    print(
        f"[*] Flag DCE stats (total={total_flag_ops:,}): "
        f"eliminated={lifter.stat_dead_flags:,} "
        f"(dead_cmp_test={lifter.stat_dead_cmp_test:,}, zero_xor={lifter.stat_zero_xor:,}), "
        f"minimal={lifter.stat_minimal_flags:,} (lahf_fused={lifter.stat_lahf_fused:,}), "
        f"full={lifter.stat_full_flags:,}",
        file=sys.stderr,
    )
    print(
        f"[*] Call stats: devirtualized_lifted={direct_lifted:,}, "
        f"devirtualized_ovr={direct_ovr:,}, "
        f"remaining_literal={rem_literal:,}, "
        f"icall_16384_sites={icall_sites:,}, "
        f"remaining_indirect={rem_indirect:,}",
        file=sys.stderr,
    )
    print(f"[*] Remaining RECOMP_TODO count: {total_todos}", file=sys.stderr)
    if total_todos:
        for line, cnt in todo_counts.most_common(20):
            print(f"    {cnt:4d}x  {line}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
