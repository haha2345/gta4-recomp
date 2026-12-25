/*
 * runtime/d3d9_bridge/sm3_ir.cpp
 *
 * Shared Direct3D 9 Shader Model 2.0 / 3.0 bytecode parser, hasher, and
 * DualBank SSA FP16 taint analyzer.
 */
#include "sm3_ir.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace gta4::sm3 {

static inline uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

uint32_t fallback_sm2_op_dwords(uint32_t op) {
    switch (op) {
        case OP_NOP: case OP_ENDLOOP: case OP_ENDREP: case OP_ELSE:
        case OP_ENDIF: case OP_BREAK: case OP_PHASE:
            return 0;
        case OP_LOOP: case OP_REP: case OP_IF: case OP_TEXKILL:
            return 1;
        case OP_MOV: case OP_RCP: case OP_RSQ: case OP_EXP: case OP_LOG:
        case OP_LIT: case OP_FRC: case OP_ABS: case OP_NRM: case OP_MOVA:
        case OP_DCL: case OP_DEFB: case OP_DSX: case OP_DSY: case OP_IFC:
        case OP_BREAKC: case OP_SINCOS: case OP_TEXCOORD:
            return 2;
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DP3: case OP_DP4:
        case OP_MIN: case OP_MAX: case OP_SLT: case OP_SGE: case OP_DST:
        case OP_M4x4: case OP_M4x3: case OP_M3x4: case OP_M3x3: case OP_M3x2:
        case OP_POW: case OP_CRS: case OP_SGN: case OP_TEXLD:
            return 3;
        case OP_MAD: case OP_LRP: case OP_CMP: case OP_DP2ADD: case OP_TEXLDL:
            return 4;
        case OP_DEF: case OP_DEFI: case OP_TEXLDD:
            return 5;
        default:
            return 0;
    }
}

uint64_t hash_bytecode(const uint32_t *bytecode, uint32_t max_dwords, uint32_t *out_dwords) {
    if (!bytecode || max_dwords == 0u) {
        if (out_dwords) *out_dwords = 0u;
        return 0ULL;
    }
    const uint32_t ver   = bytecode[0];
    const uint32_t major = (ver >> 8) & 0xFFu;
    uint32_t i = 1u;
    while (i < max_dwords) {
        const uint32_t tok = bytecode[i];
        if (tok == 0x0000FFFFu) {
            ++i;
            break;
        }
        const uint32_t op = tok & 0xFFFFu;
        if (op == OP_COMMENT) {
            const uint32_t clen = (tok >> 16) & 0x7FFFu;
            if (i + 1u + clen > max_dwords) break;
            i += 1u + clen;
            continue;
        }
        if (op == OP_PHASE) {
            ++i;
            continue;
        }
        uint32_t sz = (tok >> 24) & 0xFu;
        if (major == 2u && sz == 0u) sz = fallback_sm2_op_dwords(op);
        if (i + 1u + sz > max_dwords) break;
        i += 1u + sz;
    }
    if (out_dwords) *out_dwords = i;

    uint64_t h = 0x517cc1b727220a95ULL ^ (static_cast<uint64_t>(i) * 0x9e3779b97f4a7c15ULL);
    for (uint32_t k = 0; k < i; ++k) {
        h = splitmix64(h ^ static_cast<uint64_t>(bytecode[k]));
    }
    return h;
}

static void analyze_local_read_candidates(ParsedShader &ps) {
    ps.local_vpos_samp_mask = 0u;
    ps.vs_screen_uv_loc_mask = 0u;
    for (int i = 0; i < 16; ++i) {
        ps.vpos_uv_scale_reg[i] = 0u;
        ps.vpos_uv_scale_cx[i] = 0u;
        ps.vpos_uv_scale_cy[i] = 0u;
        ps.direct_uv_loc[i] = 0xFFu;
    }

    if (ps.is_ps) {
        enum Kind : uint8_t {
            K_UNK = 0, K_VPOS_X, K_VPOS_Y, K_BIAS_X, K_BIAS_Y, K_UV_X, K_UV_Y, K_NON_LOCAL
        };
        struct Val {
            Kind     k = K_UNK;
            uint16_t creg = 0u;
            uint8_t  ccomp = 0u;
            bool operator==(const Val &o) const {
                return k == o.k && creg == o.creg && ccomp == o.ccomp;
            }
        };
        auto join_val = [](Val a, Val b) -> Val {
            if (a.k == K_UNK) return b;
            if (b.k == K_UNK) return a;
            if (a == b) return a;
            return {K_NON_LOCAL, 0u, 0u};
        };
        auto def_scalar = [&](const Operand &op, uint32_t lane, float *out_f) -> bool {
            if (op.rtype != REG_CONST || op.has_rel || decode_src_mod(op.token) != SMOD_NONE) return false;
            auto it = ps.def_floats.find(op.rnum);
            if (it == ps.def_floats.end()) return false;
            uint32_t sc = (decode_swizzle(op.token) >> (lane * 2u)) & 3u;
            float f = 0.0f;
            std::memcpy(&f, &it->second.bits[sc], 4u);
            *out_f = f;
            return true;
        };
        auto is_nondef_const = [&](const Operand &op, uint32_t lane, uint16_t *out_r, uint8_t *out_c) -> bool {
            if (op.rtype != REG_CONST || op.has_rel || decode_src_mod(op.token) != SMOD_NONE) return false;
            if (ps.def_floats.find(op.rnum) != ps.def_floats.end()) return false;
            *out_r = static_cast<uint16_t>(op.rnum);
            *out_c = static_cast<uint8_t>((decode_swizzle(op.token) >> (lane * 2u)) & 3u);
            return true;
        };

        const uint32_t ntemp = ps.max_temp + 1u;
        std::vector<std::array<Val, 4>> st(ntemp);
        auto read_op = [&](const Operand &op, uint32_t lane) -> Val {
            if (decode_src_mod(op.token) != SMOD_NONE || op.has_rel) return {K_NON_LOCAL, 0u, 0u};
            uint32_t sc = (decode_swizzle(op.token) >> (lane * 2u)) & 3u;
            if (op.rtype == REG_MISCTYPE && op.rnum == 0u) {
                if (sc == 0u) return {K_VPOS_X, 0u, 0u};
                if (sc == 1u) return {K_VPOS_Y, 0u, 0u};
                return {K_NON_LOCAL, 0u, 0u};
            }
            if (op.rtype == REG_TEMP && op.rnum < ntemp) return st[op.rnum][sc];
            return {K_NON_LOCAL, 0u, 0u};
        };

        uint32_t samp_seen = 0u;
        uint32_t samp_vpos_ok = 0xFFFFu;
        uint32_t samp_dir_ok = 0xFFFFu;
        uint16_t s_creg[16]{};
        uint8_t  s_cx[16]{}, s_cy[16]{};
        uint8_t  s_dir_loc[16];
        std::memset(s_dir_loc, 0xFF, sizeof(s_dir_loc));

        uint32_t ctrl_depth = 0u;
        for (const auto &insn : ps.insns) {
            if (insn.op == OP_IF || insn.op == OP_IFC || insn.op == OP_LOOP || insn.op == OP_REP) {
                ++ctrl_depth;
                continue;
            }
            if (insn.op == OP_ELSE) continue;
            if (insn.op == OP_ENDIF || insn.op == OP_ENDLOOP || insn.op == OP_ENDREP) {
                if (ctrl_depth > 0u) --ctrl_depth;
                continue;
            }
            if (insn.op == OP_TEXLD || insn.op == OP_TEXLDL || insn.op == OP_TEXLDD) {
                if (insn.ops.size() >= 3u) {
                        uint32_t s = insn.ops[2].rnum & 0xFu;
                        samp_seen |= (1u << s);
                        if (ps.samplers[s].stype != SAMP_2D || insn.op != OP_TEXLD || (insn.spec & 3u) != 0u) {
                            samp_vpos_ok &= ~(1u << s);
                            samp_dir_ok &= ~(1u << s);
                        } else {
                            const Operand &cr = insn.ops[1];
                            Val vx = read_op(cr, 0u);
                            Val vy = read_op(cr, 1u);
                            if (vx.k == K_UV_X && vy.k == K_UV_Y && vx.creg == vy.creg) {
                                if (s_creg[s] == 0u && s_cx[s] == 0u && s_cy[s] == 0u) {
                                    s_creg[s] = vx.creg; s_cx[s] = vx.ccomp; s_cy[s] = vy.ccomp;
                                } else if (s_creg[s] != vx.creg || s_cx[s] != vx.ccomp || s_cy[s] != vy.ccomp) {
                                    samp_vpos_ok &= ~(1u << s);
                                }
                            } else {
                                samp_vpos_ok &= ~(1u << s);
                            }
                            if (cr.rtype == REG_INPUT && !cr.has_rel && decode_src_mod(cr.token) == SMOD_NONE &&
                                (decode_swizzle(cr.token) & 0xFu) == 0x4u && cr.rnum < 16u &&
                                ps.in_decls[cr.rnum].declared) {
                                uint32_t loc = 0u;
                                if (semantic_to_user_loc(ps.in_decls[cr.rnum].usage, ps.in_decls[cr.rnum].uindex, &loc)) {
                                    if (s_dir_loc[s] == 0xFFu) s_dir_loc[s] = static_cast<uint8_t>(loc);
                                    else if (s_dir_loc[s] != loc) samp_dir_ok &= ~(1u << s);
                                } else {
                                    samp_dir_ok &= ~(1u << s);
                                }
                            } else {
                                samp_dir_ok &= ~(1u << s);
                            }
                        }
                    }
                    if (insn_has_dst(insn.op) && !insn.ops.empty() && insn.ops[0].rtype == REG_TEMP &&
                        !insn.ops[0].has_rel && insn.ops[0].rnum < ntemp) {
                        uint32_t wm = decode_wmask(insn.ops[0].token);
                        for (uint32_t c = 0u; c < 4u; ++c) {
                            if ((wm >> c) & 1u) st[insn.ops[0].rnum][c] = {K_NON_LOCAL, 0u, 0u};
                        }
                    }
                    continue;
                }
                if (!insn_has_dst(insn.op) || insn.ops.empty()) continue;
                const Operand &dst = insn.ops[0];
                if (dst.rtype != REG_TEMP || dst.has_rel || dst.rnum >= ntemp) continue;
                const uint32_t wm = decode_wmask(dst.token);
                const uint32_t dmod = decode_dst_mod(dst.token);
                for (uint32_t c = 0u; c < 4u; ++c) {
                    if (!((wm >> c) & 1u)) continue;
                    Val outv{K_NON_LOCAL, 0u, 0u};
                    if (dmod == 0u && insn.op == OP_MOV && insn.ops.size() >= 2u) {
                        outv = read_op(insn.ops[1], c);
                    } else if (dmod == 0u && insn.op == OP_ADD && insn.ops.size() >= 3u) {
                        float bf = 0.0f;
                        Val a = read_op(insn.ops[1], c);
                        Val b = read_op(insn.ops[2], c);
                        if ((a.k == K_VPOS_X || a.k == K_VPOS_Y) && def_scalar(insn.ops[2], c, &bf) && bf >= 0.0f && bf < 1.0f) {
                            outv = {(a.k == K_VPOS_X) ? K_BIAS_X : K_BIAS_Y, 0u, 0u};
                        } else if ((b.k == K_VPOS_X || b.k == K_VPOS_Y) && def_scalar(insn.ops[1], c, &bf) && bf >= 0.0f && bf < 1.0f) {
                            outv = {(b.k == K_VPOS_X) ? K_BIAS_X : K_BIAS_Y, 0u, 0u};
                        }
                    } else if (dmod == 0u && insn.op == OP_MUL && insn.ops.size() >= 3u) {
                        uint16_t cr = 0u; uint8_t cc = 0u;
                        Val a = read_op(insn.ops[1], c);
                        Val b = read_op(insn.ops[2], c);
                        if ((a.k == K_VPOS_X || a.k == K_BIAS_X) && is_nondef_const(insn.ops[2], c, &cr, &cc)) {
                            outv = {K_UV_X, cr, cc};
                        } else if ((a.k == K_VPOS_Y || a.k == K_BIAS_Y) && is_nondef_const(insn.ops[2], c, &cr, &cc)) {
                            outv = {K_UV_Y, cr, cc};
                        } else if ((b.k == K_VPOS_X || b.k == K_BIAS_X) && is_nondef_const(insn.ops[1], c, &cr, &cc)) {
                            outv = {K_UV_X, cr, cc};
                        } else if ((b.k == K_VPOS_Y || b.k == K_BIAS_Y) && is_nondef_const(insn.ops[1], c, &cr, &cc)) {
                            outv = {K_UV_Y, cr, cc};
                        }
                    } else if (dmod == 0u && insn.op == OP_MAD && insn.ops.size() >= 4u) {
                        uint16_t cr = 0u; uint8_t cc = 0u;
                        Val a = read_op(insn.ops[1], c);
                        Val b = read_op(insn.ops[2], c);
                        float cf = 0.0f;
                        bool ok_bias = (def_scalar(insn.ops[3], c, &cf) && cf >= -1e-4f && cf <= 1e-2f);
                        if (!ok_bias && insn.ops[3].rtype == REG_CONST && !insn.ops[3].has_rel &&
                            ps.def_floats.find(insn.ops[3].rnum) == ps.def_floats.end()) {
                            ok_bias = true;
                        }
                        if (ok_bias) {
                            if ((a.k == K_VPOS_X || a.k == K_BIAS_X) && is_nondef_const(insn.ops[2], c, &cr, &cc)) {
                                outv = {K_UV_X, cr, cc};
                            } else if ((a.k == K_VPOS_Y || a.k == K_BIAS_Y) && is_nondef_const(insn.ops[2], c, &cr, &cc)) {
                                outv = {K_UV_Y, cr, cc};
                            } else if ((b.k == K_VPOS_X || b.k == K_BIAS_X) && is_nondef_const(insn.ops[1], c, &cr, &cc)) {
                                outv = {K_UV_X, cr, cc};
                            } else if ((b.k == K_VPOS_Y || b.k == K_BIAS_Y) && is_nondef_const(insn.ops[1], c, &cr, &cc)) {
                                outv = {K_UV_Y, cr, cc};
                            }
                        }
                    }
                    st[dst.rnum][c] = (ctrl_depth == 0u) ? outv : join_val(st[dst.rnum][c], outv);
                }
        }
        ps.local_vpos_samp_mask = samp_seen & samp_vpos_ok;
        for (int s = 0; s < 16; ++s) {
            if ((ps.local_vpos_samp_mask >> s) & 1u) {
                ps.vpos_uv_scale_reg[s] = s_creg[s];
                ps.vpos_uv_scale_cx[s]  = s_cx[s];
                ps.vpos_uv_scale_cy[s]  = s_cy[s];
            }
            if (((samp_seen & samp_dir_ok) >> s) & 1u) {
                ps.direct_uv_loc[s] = s_dir_loc[s];
            }
        }
    } else {
        struct Aff {
            bool    valid = false;
            bool    is_const = false;
            bool    has_small_const = false;
            uint8_t vreg = 0u, vcomp = 0u;
            float   scale = 0.0f, bias = 0.0f;
        };
        const uint32_t ntemp = ps.max_temp + 1u;
        std::vector<std::array<Aff, 4>> t_aff(ntemp);
        std::array<Aff, 4> o_pos{};
        std::array<std::array<Aff, 4>, 16> o_user{};
        auto read_aff = [&](const Operand &op, uint32_t lane) -> Aff {
            Aff a{};
            if (op.has_rel) return a;
            uint32_t sc = (decode_swizzle(op.token) >> (lane * 2u)) & 3u;
            uint32_t sm = decode_src_mod(op.token);
            float sign = (sm == SMOD_NEG) ? -1.0f : 1.0f;
            if (sm != SMOD_NONE && sm != SMOD_NEG) return a;
            if (op.rtype == REG_INPUT && op.rnum < 16u) {
                a.valid = true; a.vreg = static_cast<uint8_t>(op.rnum); a.vcomp = static_cast<uint8_t>(sc);
                a.scale = sign; a.bias = 0.0f; return a;
            }
            if (op.rtype == REG_TEMP && op.rnum < ntemp) {
                a = t_aff[op.rnum][sc];
                if (a.valid && sign < 0.0f) { a.scale = -a.scale; a.bias = -a.bias; }
                return a;
            }
            if (op.rtype == REG_CONST) {
                auto it = ps.def_floats.find(op.rnum);
                if (it != ps.def_floats.end()) {
                    float f = 0.0f; std::memcpy(&f, &it->second.bits[sc], 4u);
                    a.valid = true; a.is_const = true; a.bias = sign * f;
                }
            }
            return a;
        };
        auto eval_aff = [&](const Instruction &insn, uint32_t c) -> Aff {
            Aff r{};
            if (insn.op == OP_MOV && insn.ops.size() >= 2u) return read_aff(insn.ops[1], c);
            if (insn.op == OP_ADD && insn.ops.size() >= 3u) {
                Aff a = read_aff(insn.ops[1], c), b = read_aff(insn.ops[2], c);
                if (a.valid && !a.is_const && b.valid && b.is_const) { r = a; r.bias += b.bias; return r; }
                if (b.valid && !b.is_const && a.valid && a.is_const) { r = b; r.bias += a.bias; return r; }
                if (a.valid && !a.is_const && insn.ops[2].rtype == REG_CONST && !insn.ops[2].has_rel) {
                    r = a; r.has_small_const = true; return r;
                }
                if (b.valid && !b.is_const && insn.ops[1].rtype == REG_CONST && !insn.ops[1].has_rel) {
                    r = b; r.has_small_const = true; return r;
                }
            } else if (insn.op == OP_MUL && insn.ops.size() >= 3u) {
                Aff a = read_aff(insn.ops[1], c), b = read_aff(insn.ops[2], c);
                if (a.valid && !a.is_const && b.valid && b.is_const) { r = a; r.scale *= b.bias; r.bias *= b.bias; }
                else if (b.valid && !b.is_const && a.valid && a.is_const) { r = b; r.scale *= a.bias; r.bias *= a.bias; }
                if (r.valid && !r.is_const && std::fabs(r.scale) < 1e-6f) { r.is_const = true; r.scale = 0.0f; }
                return r;
            } else if (insn.op == OP_MAD && insn.ops.size() >= 4u) {
                Aff a = read_aff(insn.ops[1], c), b = read_aff(insn.ops[2], c), d = read_aff(insn.ops[3], c);
                Aff m{};
                if (a.valid && !a.is_const && b.valid && b.is_const) { m = a; m.scale *= b.bias; m.bias *= b.bias; }
                else if (b.valid && !b.is_const && a.valid && a.is_const) { m = b; m.scale *= a.bias; m.bias *= a.bias; }
                if (m.valid && !m.is_const && std::fabs(m.scale) < 1e-6f) { m.is_const = true; m.scale = 0.0f; }
                if (m.valid && !m.is_const && d.valid && d.is_const) { r = m; r.bias += d.bias; return r; }
                if (m.valid && m.is_const && d.valid && d.is_const) { r = d; r.bias += m.bias; return r; }
                if (m.valid && !m.is_const && insn.ops[3].rtype == REG_CONST && !insn.ops[3].has_rel) {
                    r = m; r.has_small_const = true; return r;
                }
                if (d.valid && !d.is_const &&
                    ((a.valid && a.is_const && std::fabs(a.bias) <= 1.0f && insn.ops[2].rtype == REG_CONST && !insn.ops[2].has_rel) ||
                     (b.valid && b.is_const && std::fabs(b.bias) <= 1.0f && insn.ops[1].rtype == REG_CONST && !insn.ops[1].has_rel))) {
                    r = d; r.has_small_const = true; return r;
                }
            }
            return r;
        };
        for (const auto &insn : ps.insns) {
            if (insn.op == OP_IF || insn.op == OP_IFC || insn.op == OP_LOOP || insn.op == OP_REP) {
                o_pos = {}; break;
            }
            if (!insn_has_dst(insn.op) || insn.ops.empty()) continue;
            const Operand &dst = insn.ops[0];
            if (dst.has_rel) continue;
            const uint32_t wm = decode_wmask(dst.token);
            for (uint32_t c = 0u; c < 4u; ++c) {
                if (!((wm >> c) & 1u)) continue;
                Aff v = eval_aff(insn, c);
                if (dst.rtype == REG_TEMP && dst.rnum < ntemp) t_aff[dst.rnum][c] = v;
                else if (dst.rtype == REG_RASTOUT && dst.rnum == 0u) o_pos[c] = v;
                else if (dst.rtype == REG_OUTPUT && dst.rnum < 16u) {
                    if (ps.major >= 3u && ps.out_decls[dst.rnum].declared &&
                        ps.out_decls[dst.rnum].usage == USAGE_POSITION &&
                        ps.out_decls[dst.rnum].uindex == 0u) {
                        o_pos[c] = v;
                    } else {
                        o_user[dst.rnum][c] = v;
                    }
                }
            }
        }
        auto near = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };
        if (o_pos[0].valid && !o_pos[0].is_const && !o_pos[0].has_small_const &&
            o_pos[1].valid && !o_pos[1].is_const && !o_pos[1].has_small_const &&
            o_pos[3].valid && o_pos[3].is_const && near(o_pos[3].bias, 1.0f) &&
            near(o_pos[0].scale, 2.0f) && near(o_pos[0].bias, -1.0f) &&
            ((near(o_pos[1].scale, 2.0f) && near(o_pos[1].bias, -1.0f)) ||
             (near(o_pos[1].scale, -2.0f) && near(o_pos[1].bias, 1.0f)))) {
            const bool pos_y_up = (o_pos[1].scale > 0.0f);
            for (uint32_t r = 0u; r < 16u; ++r) {
                if (!ps.out_decls[r].declared) continue;
                uint32_t loc = 0u;
                if (!semantic_to_user_loc(ps.out_decls[r].usage, ps.out_decls[r].uindex, &loc)) continue;
                const Aff &ux = o_user[r][0], &uy = o_user[r][1];
                if (!ux.valid || ux.is_const || !uy.valid || uy.is_const) continue;
                if (ux.vreg == o_pos[0].vreg && ux.vcomp == o_pos[0].vcomp &&
                    uy.vreg == o_pos[1].vreg && uy.vcomp == o_pos[1].vcomp) {
                    if (!near(ux.scale, 1.0f) || !near(ux.bias, 0.0f)) continue;
                    const bool uy_ok = pos_y_up
                        ? (near(uy.scale, -1.0f) && near(uy.bias, 1.0f))
                        : (near(uy.scale, 1.0f) && near(uy.bias, 0.0f));
                    if (uy_ok) ps.vs_screen_uv_loc_mask |= (1u << loc);
                } else if (ps.insns.size() <= 4u &&
                           ux.vreg == uy.vreg && ux.vreg < 16u &&
                           ps.in_decls[ux.vreg].declared &&
                           ps.in_decls[ux.vreg].usage == USAGE_TEXCOORD &&
                           ux.vcomp == 0u && uy.vcomp == 1u &&
                           !ux.has_small_const && !uy.has_small_const &&
                           near(ux.scale, 1.0f) && near(ux.bias, 0.0f) &&
                           near(uy.scale, 1.0f) && near(uy.bias, 0.0f)) {
                    ps.vs_screen_uv_loc_mask |= (1u << loc);
                }
            }
        }
    }
}

bool parse_bytecode(const uint32_t *bc,
                    uint32_t max_dwords,
                    int is_ps_arg,
                    ParsedShader &ps,
                    std::string &err) {
    if (!bc || max_dwords < 2u) {
        err = "null or truncated bytecode";
        return false;
    }

    const uint32_t ver     = bc[0];
    const uint32_t type_hi = (ver >> 16) & 0xFFFFu;
    if (type_hi == 0xFFFEu) {
        ps.is_ps = false;
    } else if (type_hi == 0xFFFFu) {
        ps.is_ps = true;
    } else {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "invalid SM version token 0x%08X", ver);
        err = buf;
        return false;
    }
    if ((is_ps_arg != 0) != ps.is_ps) {
        err = ps.is_ps ? "expected vertex shader, got pixel shader"
                       : "expected pixel shader, got vertex shader";
        return false;
    }

    ps.major = (ver >> 8) & 0xFFu;
    ps.minor = ver & 0xFFu;
    if (ps.major < 2u || ps.major > 3u) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "unsupported shader model %u.%u", ps.major, ps.minor);
        err = buf;
        return false;
    }

    uint32_t i = 1u;
    bool found_end = false;
    while (i < max_dwords) {
        const uint32_t tok = bc[i];
        if (tok == 0x0000FFFFu) {
            ++i;
            found_end = true;
            break;
        }
        const uint32_t op = tok & 0xFFFFu;
        if (op == OP_COMMENT) {
            const uint32_t clen = (tok >> 16) & 0x7FFFu;
            if (i + 1u + clen > max_dwords) {
                err = "truncated comment token";
                return false;
            }
            i += 1u + clen;
            continue;
        }
        if (op == OP_PHASE) {
            ++i;
            continue;
        }

        uint32_t size = (tok >> 24) & 0xFu;
        if (ps.major == 2u && size == 0u) {
            size = fallback_sm2_op_dwords(op);
        }
        if (i + 1u + size > max_dwords) {
            err = "truncated instruction";
            return false;
        }

        if (op == OP_DCL) {
            if (size >= 2u) {
                const uint32_t dcl_tok  = bc[i + 1u];
                const uint32_t dst_tok  = bc[i + 2u];
                const uint32_t rtype    = decode_reg_type(dst_tok);
                const uint32_t rnum     = decode_reg_num(dst_tok);
                const uint32_t usage    = dcl_tok & 0x1Fu;
                const uint32_t uindex   = (dcl_tok >> 16) & 0xFu;
                const uint32_t stype    = (dcl_tok >> 27) & 0xFu;
                const bool     centroid = ((dst_tok >> 20) & 0x4u) != 0u;

                if (rtype == REG_INPUT && rnum < 16u) {
                    ps.in_decls[rnum] = {true, usage, uindex, centroid};
                    ps.input_mask |= (1u << rnum);
                } else if (rtype == REG_OUTPUT && rnum < 16u && !ps.is_ps) {
                    ps.out_decls[rnum] = {true, usage, uindex, false};
                } else if (rtype == REG_ADDR_TEX && rnum < 16u && ps.is_ps) {
                    ps.in_decls[rnum] = {true, USAGE_TEXCOORD, rnum, centroid};
                } else if (rtype == REG_SAMPLER && rnum < 16u) {
                    ps.samplers[rnum] = {true, stype ? stype : SAMP_2D};
                    ps.sampler_mask |= (1u << rnum);
                    if (stype == SAMP_CUBE) ps.cube_sampler_mask |= (1u << rnum);
                    else if (stype == SAMP_VOLUME) ps.vol_sampler_mask |= (1u << rnum);
                } else if (rtype == REG_MISCTYPE) {
                    if (rnum == 0u) ps.uses_vpos = true;
                    else if (rnum == 1u) ps.uses_vface = true;
                }
            }
            i += 1u + size;
            continue;
        }

        if (op == OP_DEF && size >= 5u) {
            const uint32_t rnum = decode_reg_num(bc[i + 1u]);
            DefFloat df;
            df.idx = rnum;
            for (int k = 0; k < 4; ++k) df.bits[k] = bc[i + 2u + k];
            ps.def_floats[rnum] = df;
            i += 1u + size;
            continue;
        }
        if (op == OP_DEFI && size >= 5u) {
            const uint32_t rnum = decode_reg_num(bc[i + 1u]);
            DefInt di;
            di.idx = rnum;
            for (int k = 0; k < 4; ++k) di.vals[k] = static_cast<int32_t>(bc[i + 2u + k]);
            ps.def_ints[rnum] = di;
            i += 1u + size;
            continue;
        }
        if (op == OP_DEFB && size >= 2u) {
            const uint32_t rnum = decode_reg_num(bc[i + 1u]);
            DefBool db;
            db.idx = rnum;
            db.val = (bc[i + 2u] != 0u);
            ps.def_bools[rnum] = db;
            i += 1u + size;
            continue;
        }

        Instruction insn;
        insn.op         = op;
        insn.spec       = (tok >> 16) & 0xFFu;
        insn.predicated = ((tok >> 28) & 0x1u) != 0u;

        uint32_t p = i + 1u;
        const uint32_t end = i + 1u + size;
        while (p < end) {
            Operand opr;
            opr.token = bc[p++];
            opr.rtype = decode_reg_type(opr.token);
            opr.rnum  = decode_reg_num(opr.token);
            if (decode_rel_addr(opr.token)) {
                if (p >= end) {
                    err = "truncated relative address token";
                    return false;
                }
                opr.has_rel   = true;
                opr.rel_token = bc[p++];
                const uint32_t rel_rt = decode_reg_type(opr.rel_token);
                if (rel_rt == REG_ADDR_TEX) ps.uses_a0 = true;
                else if (rel_rt == REG_LOOP) ps.uses_aL = true;
            }
            if (opr.rtype == REG_TEMP) {
                ps.uses_temp = true;
                if (opr.rnum > ps.max_temp) ps.max_temp = opr.rnum;
            } else if (opr.rtype == REG_ADDR_TEX && !ps.is_ps) {
                ps.uses_a0 = true;
            } else if (opr.rtype == REG_LOOP) {
                ps.uses_aL = true;
            } else if (opr.rtype == REG_INPUT && opr.rnum < 16u) {
                ps.input_mask |= (1u << opr.rnum);
                if (!ps.is_ps && !ps.in_decls[opr.rnum].declared) {
                    ps.in_decls[opr.rnum] = {true, USAGE_TEXCOORD, opr.rnum, false};
                }
            } else if (opr.rtype == REG_ADDR_TEX && ps.is_ps && ps.major == 2u && opr.rnum < 8u) {
                if (!ps.in_decls[opr.rnum].declared) {
                    ps.in_decls[opr.rnum] = {true, USAGE_TEXCOORD, opr.rnum, false};
                }
            } else if (opr.rtype == REG_OUTPUT && !ps.is_ps && opr.rnum < 16u) {
                ps.output_mask |= (1u << opr.rnum);
            } else if (opr.rtype == REG_RASTOUT && !ps.is_ps) {
                if (opr.rnum == 0u) ps.output_mask |= (1u << 0);
            } else if (opr.rtype == REG_COLOROUT && ps.is_ps && opr.rnum < 8u) {
                ps.output_mask |= (1u << opr.rnum);
            } else if (opr.rtype == REG_DEPTHOUT && ps.is_ps) {
                ps.writes_depth = true;
            } else if (opr.rtype == REG_MISCTYPE && ps.is_ps) {
                if (opr.rnum == 0u) ps.uses_vpos = true;
                else if (opr.rnum == 1u) ps.uses_vface = true;
            } else if (opr.rtype == REG_SAMPLER && opr.rnum < 16u) {
                ps.sampler_mask |= (1u << opr.rnum);
                if (!ps.samplers[opr.rnum].declared) {
                    ps.samplers[opr.rnum] = {true, SAMP_2D};
                }
            } else if (opr.rtype == REG_CONST && opr.has_rel) {
                ps.uses_rel_const = true;
            }
            insn.ops.push_back(opr);
        }

        for (size_t k = 0; k < insn.ops.size(); ++k) {
            const auto &opr = insn.ops[k];
            if (opr.rtype == REG_CONST) {
                if (opr.has_rel) {
                    ps.max_const_reg = ps.is_ps ? kMaxPsConstRegs : kMaxConstRegs;
                } else {
                    uint32_t span = 1u;
                    if (k == 2u && (op == OP_M4x4 || op == OP_M3x4)) span = 4u;
                    else if (k == 2u && (op == OP_M4x3 || op == OP_M3x3)) span = 3u;
                    else if (k == 2u && op == OP_M3x2) span = 2u;
                    for (uint32_t r = opr.rnum; r < opr.rnum + span; ++r) {
                        if (ps.def_floats.find(r) == ps.def_floats.end()) {
                            if (r + 1u > ps.max_const_reg) ps.max_const_reg = r + 1u;
                        }
                    }
                }
            }
        }

        ps.insns.push_back(std::move(insn));
        i += 1u + size;
    }

    if (!found_end) {
        err = "missing D3DSIO_END (0x0000FFFF)";
        return false;
    }

    ps.dword_len = i;
    uint32_t dummy_len = 0u;
    ps.hash64 = hash_bytecode(bc, i, &dummy_len);

    if (!ps.is_ps) {
        if (ps.major >= 3u) {
            for (uint32_t r = 0; r < 16u; ++r) {
                if (!ps.out_decls[r].declared) continue;
                uint32_t loc = 0u;
                if (semantic_to_user_loc(ps.out_decls[r].usage, ps.out_decls[r].uindex, &loc)) {
                    ps.vs_out_loc_mask |= (1u << loc);
                }
            }
        } else {
            ps.vs_out_loc_mask |= (1u << 0) | (1u << 1);
            for (uint32_t r = 0; r < 8u; ++r) {
                if (ps.output_mask & (1u << r)) {
                    ps.vs_out_loc_mask |= (1u << (kLocTexcoordBase + r));
                }
            }
        }
    } else {
        if (ps.major >= 3u) {
            for (uint32_t r = 0; r < 16u; ++r) {
                if (!ps.in_decls[r].declared) continue;
                uint32_t loc = 0u;
                if (semantic_to_user_loc(ps.in_decls[r].usage, ps.in_decls[r].uindex, &loc)) {
                    ps.ps_in_loc_mask |= (1u << loc);
                }
            }
        } else {
            for (uint32_t r = 0; r < 2u; ++r) {
                if (ps.input_mask & (1u << r)) {
                    ps.ps_in_loc_mask |= (1u << r);
                }
            }
            for (uint32_t r = 0; r < 8u; ++r) {
                if (ps.in_decls[r].declared) {
                    ps.ps_in_loc_mask |= (1u << (kLocTexcoordBase + r));
                }
            }
        }
    }
    analyze_local_read_candidates(ps);
    return true;
}

bool RegDefSet::merge_from(const RegDefSet &other) {
    if (other.defs.empty()) return false;
    if (defs.empty()) {
        defs = other.defs;
        return true;
    }
    bool changed = false;
    for (uint16_t d : other.defs) {
        auto it = std::lower_bound(defs.begin(), defs.end(), d);
        if (it == defs.end() || *it != d) {
            defs.insert(it, d);
            changed = true;
        }
    }
    return changed;
}

void RegDefSet::add_def(uint16_t d) {
    auto it = std::lower_bound(defs.begin(), defs.end(), d);
    if (it == defs.end() || *it != d) {
        defs.insert(it, d);
    }
}

namespace {
using StateGrid = std::vector<std::array<RegDefSet, 4>>;

struct IfFrame {
    StateGrid pre_state;
    StateGrid then_state;
    bool      has_else = false;
};

struct LoopFrame {
    size_t                 loop_insn_idx = 0;
    StateGrid              pre_state;
    std::vector<StateGrid> break_states;
};

static void merge_state(StateGrid &dst, const StateGrid &src) {
    for (size_t r = 0; r < dst.size(); ++r) {
        for (size_t c = 0; c < 4u; ++c) {
            dst[r][c].merge_from(src[r][c]);
        }
    }
}
} /* namespace */

bool is_def_float_fp16_safe(const DefFloat &df, uint32_t swiz, uint32_t lane_mask) {
    for (uint32_t lane = 0; lane < 4u; ++lane) {
        if (!((lane_mask >> lane) & 1u)) continue;
        const uint32_t sc = (swiz >> (lane * 2u)) & 0x3u;
        float v = 0.0f;
        std::memcpy(&v, &df.bits[sc], sizeof(v));
        if (std::isnan(v) || std::isinf(v)) return false;
        const float av = std::fabs(v);
        if (av > 65504.0f || (av > 0.0f && av < 6.103515625e-5f)) {
            return false;
        }
    }
    return true;
}

uint32_t operand_needed_lanes(const Instruction &insn, size_t op_idx) {
    uint32_t lanes = 0xFu;
    switch (insn.op) {
        case OP_MOV: case OP_ADD: case OP_SUB: case OP_MUL: case OP_MAD:
        case OP_MIN: case OP_MAX: case OP_SLT: case OP_SGE: case OP_CMP:
        case OP_LRP: case OP_FRC: case OP_ABS: case OP_SGN: case OP_DSX: case OP_DSY:
            if (!insn.ops.empty()) {
                const uint32_t wm = decode_wmask(insn.ops[0].token);
                lanes = (wm != 0u) ? wm : 0xFu;
            }
            break;
        case OP_DP3: case OP_CRS: case OP_NRM:
            lanes = 0x7u;
            break;
        case OP_DP4:
            lanes = 0xFu;
            break;
        case OP_DP2ADD:
            lanes = (op_idx <= 2u) ? 0x3u : 0x1u;
            break;
        case OP_RCP: case OP_RSQ: case OP_EXP: case OP_LOG:
        case OP_POW: case OP_SINCOS: case OP_IFC: case OP_BREAKC:
            lanes = 0x1u;
            break;
        case OP_LIT:
            lanes = 0xBu;
            break;
        case OP_DST:
            lanes = (op_idx == 1u) ? 0x6u : 0xAu;
            break;
        case OP_M4x4: case OP_M4x3:
            lanes = 0xFu;
            break;
        case OP_M3x4: case OP_M3x3: case OP_M3x2:
            lanes = (op_idx == 1u) ? 0x7u : 0xFu;
            break;
        case OP_TEXKILL: {
            const uint32_t wm = decode_wmask(insn.ops[0].token);
            lanes = (wm == 0xFu || wm == 0x7u) ? 0x7u : (wm != 0u ? wm : 0x7u);
            break;
        }
        case OP_TEXLD: case OP_TEXLDL: case OP_TEXLDD:
        default:
            lanes = 0xFu;
            break;
    }
    if (op_idx < insn.ops.size() && insn.op != OP_TEXKILL) {
        const uint32_t smod = decode_src_mod(insn.ops[op_idx].token);
        if (smod == SMOD_DZ) lanes |= 0x4u;
        else if (smod == SMOD_DW) lanes |= 0x8u;
    }
    return lanes;
}

bool insn_has_dst(uint32_t op) {
    switch (op) {
        case OP_NOP: case OP_TEXKILL: case OP_IF: case OP_IFC:
        case OP_ELSE: case OP_ENDIF: case OP_REP: case OP_ENDREP:
        case OP_LOOP: case OP_ENDLOOP: case OP_BREAK: case OP_BREAKC:
            return false;
        default:
            return true;
    }
}

bool is_inherent_fp32_math_op(uint32_t op) {
    switch (op) {
        case OP_TEXLD: case OP_TEXLDL: case OP_TEXLDD:
        case OP_RCP: case OP_RSQ: case OP_NRM:
        case OP_EXP: case OP_LOG: case OP_POW:
        case OP_LIT: case OP_SINCOS:
        case OP_DSX: case OP_DSY:
        case OP_M4x4: case OP_M4x3: case OP_M3x4: case OP_M3x3: case OP_M3x2:
            return true;
        default:
            return false;
    }
}

uint32_t matrix_rows_for_op(uint32_t op) {
    switch (op) {
        case OP_M4x4: case OP_M3x4: return 4u;
        case OP_M4x3: case OP_M3x3: return 3u;
        case OP_M3x2: return 2u;
        default: return 0u;
    }
}

const RegDefSet *Fp16Analysis::find_rdef(size_t insn_idx, uint32_t rnum, uint32_t comp) const {
    if (insn_idx >= insn_temp_reads.size() || comp >= 4u) return nullptr;
    for (const auto &e : insn_temp_reads[insn_idx]) {
        if (e.reg == rnum) return &e.comps[comp];
    }
    return nullptr;
}

bool Fp16Analysis::is_ps_reg_allowed(const ParsedShader &ps, uint32_t ps_allowed_loc_mask,
                                     uint32_t rtype, uint32_t rnum) const {
    if (!ps.is_ps) return true;
    if (ps.major >= 3u) {
        if (rtype == REG_INPUT && rnum < 16u && ps.in_decls[rnum].declared) {
            uint32_t loc = 0u;
            if (semantic_to_user_loc(ps.in_decls[rnum].usage, ps.in_decls[rnum].uindex, &loc)) {
                return ((ps_allowed_loc_mask >> loc) & 1u) != 0u;
            }
        }
        return false;
    }
    if (rtype == REG_INPUT && rnum < 2u) {
        return ((ps_allowed_loc_mask >> rnum) & 1u) != 0u;
    }
    if (rtype == REG_ADDR_TEX && rnum < 8u) {
        const uint32_t loc = kLocTexcoordBase + rnum;
        return ((ps_allowed_loc_mask >> loc) & 1u) != 0u;
    }
    return false;
}

bool Fp16Analysis::is_ps_input_fp16(const ParsedShader &ps, uint32_t rnum) const {
    if (!ps.is_ps) return false;
    if (ps.major >= 3u) {
        if (rnum < 16u && ps.in_decls[rnum].declared) {
            uint32_t loc = 0u;
            if (semantic_to_user_loc(ps.in_decls[rnum].usage, ps.in_decls[rnum].uindex, &loc)) {
                return loc <= 1u;
            }
        }
        return false;
    }
    return rnum < 2u;
}

bool Fp16Analysis::is_operand_fp32(const ParsedShader &ps, uint32_t ps_allowed_loc_mask,
                                   size_t insn_idx, size_t op_idx, uint32_t lane_mask,
                                   bool adreno_relaxed_fp16) const {
    const Instruction &insn = ps.insns[insn_idx];
    const Operand &opr = insn.ops[op_idx];
    switch (opr.rtype) {
        case REG_TEMP: {
            const uint32_t swiz = (insn.op == OP_TEXKILL) ? 0xE4u : decode_swizzle(opr.token);
            for (uint32_t lane = 0; lane < 4u; ++lane) {
                if (!((lane_mask >> lane) & 1u)) continue;
                const uint32_t sc = (swiz >> (lane * 2u)) & 0x3u;
                const RegDefSet *rds = find_rdef(insn_idx, opr.rnum, sc);
                if (!rds) continue;
                for (uint16_t d : rds->defs) {
                    if (is_fp32_out[d]) return true;
                }
            }
            return false;
        }
        case REG_INPUT:
            if (!is_ps_reg_allowed(ps, ps_allowed_loc_mask, REG_INPUT, opr.rnum)) return false;
            return !is_ps_input_fp16(ps, opr.rnum);
        case REG_CONST: {
            if (opr.has_rel) return true;
            auto it = ps.def_floats.find(opr.rnum);
            if (it == ps.def_floats.end()) return !adreno_relaxed_fp16;
            return !is_def_float_fp16_safe(it->second, decode_swizzle(opr.token), lane_mask);
        }
        case REG_ADDR_TEX:
        case REG_MISCTYPE:
            return true;
        default:
            return false;
    }
}

static bool has_unsafe_fp16_const_operand(const ParsedShader &ps, size_t insn_idx) {
    const Instruction &insn = ps.insns[insn_idx];
    for (size_t k = 1; k < insn.ops.size(); ++k) {
        if (insn.op == OP_SINCOS && k > 1u) break;
        const Operand &opr = insn.ops[k];
        const uint32_t smod = decode_src_mod(opr.token);
        if (smod == SMOD_DZ || smod == SMOD_DW) return true;
        if (opr.rtype == REG_CONST && !opr.has_rel) {
            auto it = ps.def_floats.find(opr.rnum);
            if (it != ps.def_floats.end()) {
                const uint32_t lanes = operand_needed_lanes(insn, k);
                if (!is_def_float_fp16_safe(it->second, decode_swizzle(opr.token), lanes)) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool Fp16Analysis::can_exec_fp16(const ParsedShader &ps, uint32_t ps_allowed_loc_mask,
                                 size_t idx, bool adreno_relaxed_fp16) const {
    if (!ps.is_ps || !enabled) return false;
    const auto &insn = ps.insns[idx];
    if (is_fp32_sink_def[idx]) return false;
    if (insn.ops.empty()) return false;
    if (adreno_relaxed_fp16) {
        if (is_inherent_fp32_math_op(insn.op)) {
            const uint32_t dmod = decode_dst_mod(insn.ops[0].token);
            return (dmod & 0x2u) != 0u;
        }
        const uint32_t dmod = decode_dst_mod(insn.ops[0].token);
        if (dmod & 0x2u) return true;
        return !has_unsafe_fp16_const_operand(ps, idx);
    }
    if (is_inherent_fp32_math_op(insn.op)) return false;
    const uint32_t dmod = decode_dst_mod(insn.ops[0].token);
    if (dmod & 0x2u) return true; /* _pp */
    for (size_t k = 1; k < insn.ops.size(); ++k) {
        if (insn.op == OP_SINCOS && k > 1u) break;
        const uint32_t lanes = operand_needed_lanes(insn, k);
        if (is_operand_fp32(ps, ps_allowed_loc_mask, idx, k, lanes, adreno_relaxed_fp16)) return false;
    }
    return true;
}

void Fp16Analysis::analyze(const ParsedShader &ps,
                           uint32_t ps_allowed_loc_mask,
                           uint32_t ps_fp32_rt_mask,
                           bool disable_depth_out,
                           bool adreno_relaxed_fp16,
                           uint32_t fp32_sampler_mask) {
    const size_t n_insns = ps.insns.size();
    enabled     = false;
    any_r_temp  = ps.uses_temp;
    any_hr_temp = false;
    insn_temp_reads.clear();
    is_fp32_sink_def.clear();
    is_fp32_sink_read.clear();
    is_fp32_out.clear();
    def_bank.clear();

    if (!ps.is_ps || n_insns == 0 || n_insns > 65535u) return;

    bool has_loops = false;
    uint32_t max_temp_needed = ps.uses_temp ? (ps.max_temp + 1u) : 0u;
    for (const auto &insn : ps.insns) {
        if (insn.op == OP_REP || insn.op == OP_LOOP) has_loops = true;
        for (size_t k = 0; k < insn.ops.size(); ++k) {
            const auto &opr = insn.ops[k];
            if (opr.rtype == REG_TEMP && opr.has_rel) return;
            if (k == 2u && opr.rtype == REG_TEMP) {
                const uint32_t rows = matrix_rows_for_op(insn.op);
                if (rows > 0u && opr.rnum + rows > max_temp_needed) {
                    max_temp_needed = opr.rnum + rows;
                }
            }
        }
    }

    enabled   = true;
    num_temps = max_temp_needed;
    insn_temp_reads.assign(n_insns, {});

    auto snapshot_temp_read = [&](size_t insn_idx, uint32_t rnum, const StateGrid &state) {
        if (rnum >= num_temps) return;
        for (const auto &e : insn_temp_reads[insn_idx]) {
            if (e.reg == rnum) return;
        }
        ReadTempEntry entry;
        entry.reg   = rnum;
        entry.comps = state[rnum];
        insn_temp_reads[insn_idx].push_back(std::move(entry));
    };

    const int num_passes = has_loops ? 2 : 1;
    std::vector<StateGrid> loop_backedge_state(n_insns);
    std::vector<uint8_t>   loop_has_backedge(n_insns, 0u);

    for (int pass = 0; pass < num_passes; ++pass) {
        const bool record_reads = (pass == num_passes - 1);
        StateGrid cur_state(num_temps);
        std::vector<IfFrame>   if_stack;
        std::vector<LoopFrame> loop_stack;

        for (size_t i = 0; i < n_insns; ++i) {
            const auto &insn = ps.insns[i];
            if (insn.op == OP_REP || insn.op == OP_LOOP) {
                if (pass == 1 && loop_has_backedge[i]) {
                    merge_state(cur_state, loop_backedge_state[i]);
                }
                LoopFrame lf;
                lf.loop_insn_idx = i;
                lf.pre_state     = cur_state;
                loop_stack.push_back(std::move(lf));
                continue;
            }
            if (insn.op == OP_ENDREP || insn.op == OP_ENDLOOP) {
                if (!loop_stack.empty()) {
                    LoopFrame lf = std::move(loop_stack.back());
                    loop_stack.pop_back();
                    if (pass == 0) {
                        loop_backedge_state[lf.loop_insn_idx] = cur_state;
                        loop_has_backedge[lf.loop_insn_idx]   = 1u;
                    }
                    merge_state(cur_state, lf.pre_state);
                    for (const auto &bs : lf.break_states) merge_state(cur_state, bs);
                }
                continue;
            }
            if (insn.op == OP_IF || insn.op == OP_IFC) {
                if (record_reads && insn.op == OP_IFC) {
                    for (size_t k = 0; k < std::min<size_t>(2, insn.ops.size()); ++k) {
                        if (insn.ops[k].rtype == REG_TEMP) snapshot_temp_read(i, insn.ops[k].rnum, cur_state);
                    }
                }
                IfFrame fr;
                fr.pre_state = cur_state;
                if_stack.push_back(std::move(fr));
                continue;
            }
            if (insn.op == OP_ELSE) {
                if (!if_stack.empty()) {
                    if_stack.back().then_state = cur_state;
                    if_stack.back().has_else   = true;
                    cur_state = if_stack.back().pre_state;
                }
                continue;
            }
            if (insn.op == OP_ENDIF) {
                if (!if_stack.empty()) {
                    IfFrame fr = std::move(if_stack.back());
                    if_stack.pop_back();
                    merge_state(cur_state, fr.has_else ? fr.then_state : fr.pre_state);
                }
                continue;
            }
            if (insn.op == OP_BREAK) {
                if (!loop_stack.empty()) loop_stack.back().break_states.push_back(cur_state);
                continue;
            }
            if (insn.op == OP_BREAKC) {
                if (record_reads) {
                    for (size_t k = 0; k < std::min<size_t>(2, insn.ops.size()); ++k) {
                        if (insn.ops[k].rtype == REG_TEMP) snapshot_temp_read(i, insn.ops[k].rnum, cur_state);
                    }
                }
                if (!loop_stack.empty()) loop_stack.back().break_states.push_back(cur_state);
                continue;
            }
            if (insn.op == OP_TEXKILL) {
                if (record_reads && !insn.ops.empty() && insn.ops[0].rtype == REG_TEMP) {
                    snapshot_temp_read(i, insn.ops[0].rnum, cur_state);
                }
                continue;
            }
            if (!insn_has_dst(insn.op)) continue;

            if (record_reads) {
                for (size_t k = 1; k < insn.ops.size(); ++k) {
                    const auto &opr = insn.ops[k];
                    if (opr.rtype == REG_TEMP) {
                        const uint32_t rows = (k == 2u) ? matrix_rows_for_op(insn.op) : 0u;
                        if (rows > 0u) {
                            for (uint32_t r = 0; r < rows; ++r) snapshot_temp_read(i, opr.rnum + r, cur_state);
                        } else {
                            snapshot_temp_read(i, opr.rnum, cur_state);
                        }
                    }
                }
            }

            if (!insn.ops.empty() && insn.ops[0].rtype == REG_TEMP && !insn.ops[0].has_rel) {
                const uint32_t r = insn.ops[0].rnum;
                const uint32_t wm = decode_wmask(insn.ops[0].token);
                const bool in_loop = !loop_stack.empty();
                if (r < num_temps) {
                    for (uint32_t c = 0; c < 4u; ++c) {
                        if ((wm >> c) & 1u) {
                            if (!in_loop) cur_state[r][c].defs.clear();
                            cur_state[r][c].add_def(static_cast<uint16_t>(i));
                        }
                    }
                }
            }
        }
    }

    is_fp32_sink_def.assign(n_insns, 0u);
    is_fp32_sink_read.assign(n_insns, {{0, 0, 0, 0, 0, 0}});

    for (size_t i = 0; i < n_insns; ++i) {
        const auto &insn = ps.insns[i];
        if (insn.op == OP_IFC || insn.op == OP_BREAKC ||
            (insn.op == OP_TEXKILL && !adreno_relaxed_fp16)) {
            for (size_t k = 0; k < std::min<size_t>(insn.ops.size(), 6u); ++k) {
                is_fp32_sink_read[i][k] = 1u;
            }
            continue;
        }
        if (!insn_has_dst(insn.op) || insn.ops.empty()) continue;

        const Operand &dst = insn.ops[0];
        if (dst.rtype == REG_DEPTHOUT && !disable_depth_out) {
            is_fp32_sink_def[i] = 1u;
        } else if (dst.rtype == REG_COLOROUT && dst.rnum < 4u &&
                   ((ps_fp32_rt_mask >> dst.rnum) & 1u) != 0u) {
            is_fp32_sink_def[i] = 1u;
        } else if (insn.predicated) {
            is_fp32_sink_def[i] = 1u;
        }

        if (insn.op == OP_TEXLD || insn.op == OP_TEXLDL || insn.op == OP_TEXLDD) {
            for (size_t k = 1; k < std::min<size_t>(insn.ops.size(), 6u); ++k) {
                if (k != 2u) is_fp32_sink_read[i][k] = 1u;
            }
        } else if (is_inherent_fp32_math_op(insn.op)) {
            const uint32_t dmod = decode_dst_mod(insn.ops[0].token);
            if (!(adreno_relaxed_fp16 && (dmod & 0x2u) != 0u)) {
                for (size_t k = 1; k < std::min<size_t>(insn.ops.size(), 6u); ++k) {
                    is_fp32_sink_read[i][k] = 1u;
                }
            }
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < n_insns; ++i) {
            const auto &insn = ps.insns[i];
            if (is_fp32_sink_def[i] && insn_has_dst(insn.op)) {
                for (size_t k = 1; k < std::min<size_t>(insn.ops.size(), 6u); ++k) {
                    if (!(insn.op == OP_TEXLD || insn.op == OP_TEXLDL || insn.op == OP_TEXLDD) || k != 2u) {
                        if (!is_fp32_sink_read[i][k]) {
                            is_fp32_sink_read[i][k] = 1u;
                            changed = true;
                        }
                    }
                }
            }
            for (size_t k = 0; k < std::min<size_t>(insn.ops.size(), 6u); ++k) {
                if (!is_fp32_sink_read[i][k]) continue;
                if (k == 0u && insn_has_dst(insn.op)) continue;
                const Operand &opr = insn.ops[k];
                if (opr.rtype != REG_TEMP) continue;

                const uint32_t lanes  = operand_needed_lanes(insn, k);
                const uint32_t swiz   = (insn.op == OP_TEXKILL) ? 0xE4u : decode_swizzle(opr.token);
                const uint32_t rows   = (k == 2u) ? matrix_rows_for_op(insn.op) : 1u;
                const uint32_t n_regs = (rows > 0u) ? rows : 1u;
                for (uint32_t r_off = 0; r_off < n_regs; ++r_off) {
                    for (uint32_t lane = 0; lane < 4u; ++lane) {
                        if (!((lanes >> lane) & 1u)) continue;
                        const uint32_t sc = (swiz >> (lane * 2u)) & 0x3u;
                        const RegDefSet *rds = find_rdef(i, opr.rnum + r_off, sc);
                        if (!rds) continue;
                        for (uint16_t d : rds->defs) {
                            if (!is_fp32_sink_def[d]) {
                                is_fp32_sink_def[d] = 1u;
                                changed = true;
                            }
                        }
                    }
                }
            }
        }
    }

    is_fp32_out.assign(n_insns, 0u);
    std::vector<uint8_t> is_depth_taint(n_insns, 0u);
    changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < n_insns; ++i) {
            const auto &insn = ps.insns[i];
            if (!insn_has_dst(insn.op) || insn.ops.empty()) continue;

            const uint32_t dmod    = decode_dst_mod(insn.ops[0].token);
            const bool     has_sat = (dmod & 0x1u) != 0u;
            const bool     has_pp  = (dmod & 0x2u) != 0u;

            bool depth_taint_src = false;
            bool cmp_sel_depth_taint = false;
            if (fp32_sampler_mask != 0u &&
                insn.op != OP_TEXLD && insn.op != OP_TEXLDL && insn.op != OP_TEXLDD) {
                for (size_t k = 1; k < insn.ops.size(); ++k) {
                    if (insn.op == OP_SINCOS && k > 1u) break;
                    const Operand &opr = insn.ops[k];
                    if (opr.rtype != REG_TEMP) continue;
                    const uint32_t lanes  = operand_needed_lanes(insn, k);
                    const uint32_t swiz   = decode_swizzle(opr.token);
                    const uint32_t rows   = (k == 2u) ? matrix_rows_for_op(insn.op) : 1u;
                    const uint32_t n_regs = (rows > 0u) ? rows : 1u;
                    bool hit = false;
                    for (uint32_t r_off = 0u; r_off < n_regs && !hit; ++r_off) {
                        for (uint32_t lane = 0u; lane < 4u && !hit; ++lane) {
                            if (!((lanes >> lane) & 1u)) continue;
                            const uint32_t sc = (swiz >> (lane * 2u)) & 0x3u;
                            const RegDefSet *rds = find_rdef(i, opr.rnum + r_off, sc);
                            if (!rds) continue;
                            for (uint16_t d : rds->defs) {
                                if (is_depth_taint[d]) { hit = true; break; }
                            }
                        }
                    }
                    if (hit) {
                        if (insn.op == OP_CMP && k == 1u) {
                            cmp_sel_depth_taint = true;
                        } else {
                            depth_taint_src = true;
                            break;
                        }
                    }
                }
            }

            bool is_fp32_samp_tex = false;
            if ((insn.op == OP_TEXLD || insn.op == OP_TEXLDL || insn.op == OP_TEXLDD) &&
                fp32_sampler_mask != 0u && insn.ops.size() >= 3u) {
                is_fp32_samp_tex = ((fp32_sampler_mask >> (insn.ops[2].rnum & 0xFu)) & 1u) != 0u;
            }

            bool out_fp32 = false;
            bool out_depth_taint = false;
            if (is_fp32_samp_tex) {
                out_fp32 = true;
                out_depth_taint = true;
            } else if (depth_taint_src || cmp_sel_depth_taint) {
                out_fp32 = true;
                out_depth_taint = depth_taint_src && !has_sat;
            } else if (is_fp32_sink_def[i]) {
                out_fp32 = true;
            } else if (insn.op == OP_TEXLD || insn.op == OP_TEXLDL || insn.op == OP_TEXLDD) {
                out_fp32 = adreno_relaxed_fp16 ? false : !(has_pp || has_sat);
            } else if (is_inherent_fp32_math_op(insn.op)) {
                out_fp32 = !has_pp || (adreno_relaxed_fp16 && has_unsafe_fp16_const_operand(ps, i));
            } else if (adreno_relaxed_fp16) {
                /* Sink-driven FP16: non-sink color/lighting math stays FP16 unless a
                 * literal constant overflows/underflows FP16 or uses DZ/DW projection. */
                out_fp32 = has_unsafe_fp16_const_operand(ps, i);
            } else if (has_pp || has_sat) {
                out_fp32 = false;
            } else if (insn.op == OP_SLT || insn.op == OP_SGE ||
                       insn.op == OP_FRC || insn.op == OP_SGN) {
                out_fp32 = false;
            } else if (insn.op == OP_CMP) {
                const uint32_t l2 = operand_needed_lanes(insn, 2);
                const uint32_t l3 = operand_needed_lanes(insn, 3);
                out_fp32 = (insn.ops.size() > 2u && is_operand_fp32(ps, ps_allowed_loc_mask, i, 2, l2, adreno_relaxed_fp16)) ||
                           (insn.ops.size() > 3u && is_operand_fp32(ps, ps_allowed_loc_mask, i, 3, l3, adreno_relaxed_fp16));
            } else {
                for (size_t k = 1; k < insn.ops.size(); ++k) {
                    if (insn.op == OP_SINCOS && k > 1u) break;
                    const uint32_t lanes = operand_needed_lanes(insn, k);
                    if (is_operand_fp32(ps, ps_allowed_loc_mask, i, k, lanes, adreno_relaxed_fp16)) {
                        out_fp32 = true;
                        break;
                    }
                }
            }

            const uint8_t v = out_fp32 ? 1u : 0u;
            const uint8_t dt = out_depth_taint ? 1u : 0u;
            if (is_fp32_out[i] != v || is_depth_taint[i] != dt) {
                is_fp32_out[i] = v;
                is_depth_taint[i] = dt;
                changed = true;
            }
        }
    }

    const size_t uf_n = n_insns * 4u;
    std::vector<uint32_t> uf_parent(uf_n);
    std::vector<uint8_t>  uf_fp32(uf_n, 0u);
    for (size_t i = 0; i < n_insns; ++i) {
        for (size_t c = 0; c < 4u; ++c) {
            const size_t id = i * 4u + c;
            uf_parent[id] = static_cast<uint32_t>(id);
            uf_fp32[id]   = is_fp32_out[i];
        }
    }

    auto uf_find = [&](uint32_t x) -> uint32_t {
        while (uf_parent[x] != x) {
            uf_parent[x] = uf_parent[uf_parent[x]];
            x = uf_parent[x];
        }
        return x;
    };
    auto uf_union = [&](uint32_t a, uint32_t b) {
        const uint32_t ra = uf_find(a);
        const uint32_t rb = uf_find(b);
        if (ra != rb) {
            uf_parent[rb] = ra;
            uf_fp32[ra]   = static_cast<uint8_t>(uf_fp32[ra] | uf_fp32[rb]);
        }
    };

    for (size_t i = 0; i < n_insns; ++i) {
        const auto &insn = ps.insns[i];
        const size_t start_k = insn_has_dst(insn.op) ? 1u : 0u;
        for (size_t k = start_k; k < insn.ops.size(); ++k) {
            if (insn.op == OP_SINCOS && k > 1u) break;
            const Operand &opr = insn.ops[k];
            if (opr.rtype != REG_TEMP) continue;
            const uint32_t lanes  = operand_needed_lanes(insn, k);
            const uint32_t swiz   = (insn.op == OP_TEXKILL) ? 0xE4u : decode_swizzle(opr.token);
            const uint32_t rows   = (k == 2u) ? matrix_rows_for_op(insn.op) : 1u;
            const uint32_t n_regs = (rows > 0u) ? rows : 1u;
            for (uint32_t r_off = 0; r_off < n_regs; ++r_off) {
                for (uint32_t lane = 0; lane < 4u; ++lane) {
                    if (!((lanes >> lane) & 1u)) continue;
                    const uint32_t sc = (swiz >> (lane * 2u)) & 0x3u;
                    const RegDefSet *rds = find_rdef(i, opr.rnum + r_off, sc);
                    if (!rds || rds->defs.size() <= 1u) continue;
                    const uint32_t base_node = static_cast<uint32_t>(rds->defs[0]) * 4u + sc;
                    for (size_t m = 1; m < rds->defs.size(); ++m) {
                        uf_union(base_node, static_cast<uint32_t>(rds->defs[m]) * 4u + sc);
                    }
                }
            }
        }
    }

    def_bank.assign(n_insns, {{BANK_FP32, BANK_FP32, BANK_FP32, BANK_FP32}});
    any_r_temp  = false;
    any_hr_temp = false;
    for (size_t i = 0; i < n_insns; ++i) {
        const auto &insn = ps.insns[i];
        if (!insn_has_dst(insn.op) || insn.ops.empty()) continue;
        if (insn.ops[0].rtype != REG_TEMP || insn.ops[0].has_rel) continue;
        const uint32_t wm = decode_wmask(insn.ops[0].token);
        for (uint32_t c = 0; c < 4u; ++c) {
            if (!((wm >> c) & 1u)) continue;
            const uint32_t root = uf_find(static_cast<uint32_t>(i) * 4u + c);
            if (uf_fp32[root]) {
                def_bank[i][c] = BANK_FP32;
                any_r_temp = true;
            } else {
                def_bank[i][c] = BANK_FP16;
                any_hr_temp = true;
            }
        }
    }
}

} /* namespace gta4::sm3 */
