/*
 * runtime/d3d9_bridge/metal_shader.cpp
 *
 * Self-contained D3D9 SM2.0 / SM3.0 bytecode -> Metal 3.0 Shading Language (MSL)
 * translator and built-in helper shader library.
 */

#include "metal_shader.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// ============================================================================
// SM2.0 / SM3.0 Token Constants
// ============================================================================
enum SmOpcode : uint32_t {
    OP_NOP      = 0x00,
    OP_MOV      = 0x01,
    OP_ADD      = 0x02,
    OP_SUB      = 0x03,
    OP_MAD      = 0x04,
    OP_MUL      = 0x05,
    OP_RCP      = 0x06,
    OP_RSQ      = 0x07,
    OP_DP3      = 0x08,
    OP_DP4      = 0x09,
    OP_MIN      = 0x0A,
    OP_MAX      = 0x0B,
    OP_SLT      = 0x0C,
    OP_SGE      = 0x0D,
    OP_EXP      = 0x0E,
    OP_LOG      = 0x0F,
    OP_LIT      = 0x10,
    OP_DST      = 0x11,
    OP_LRP      = 0x12,
    OP_FRC      = 0x13,
    OP_M4x4     = 0x14,
    OP_M4x3     = 0x15,
    OP_M3x4     = 0x16,
    OP_M3x3     = 0x17,
    OP_M3x2     = 0x18,
    OP_LOOP     = 0x1B,
    OP_ENDLOOP  = 0x1D,
    OP_DCL      = 0x1F,
    OP_POW      = 0x20,
    OP_CRS      = 0x21,
    OP_SGN      = 0x22,
    OP_ABS      = 0x23,
    OP_NRM      = 0x24,
    OP_SINCOS   = 0x25,
    OP_REP      = 0x26,
    OP_ENDREP   = 0x27,
    OP_IF       = 0x28,
    OP_IFC      = 0x29,
    OP_ELSE     = 0x2A,
    OP_ENDIF    = 0x2B,
    OP_BREAK    = 0x2C,
    OP_BREAKC   = 0x2D,
    OP_MOVA     = 0x2E,
    OP_DEFB     = 0x2F,
    OP_DEFI     = 0x30,
    OP_TEXCOORD = 0x40,
    OP_TEXKILL  = 0x41,
    OP_TEXLD    = 0x42,
    OP_DEF      = 0x51,
    OP_CMP      = 0x58,
    OP_DP2ADD   = 0x5A,
    OP_DSX      = 0x5B,
    OP_DSY      = 0x5C,
    OP_TEXLDD   = 0x5D,
    OP_TEXLDL   = 0x5F,
    OP_PHASE    = 0xFFFD,
    OP_COMMENT  = 0xFFFE,
    OP_END      = 0xFFFF
};

enum SmRegType : uint32_t {
    REG_TEMP      = 0,
    REG_INPUT     = 1,
    REG_CONST     = 2,
    REG_ADDR_TEX  = 3,
    REG_RASTOUT   = 4,
    REG_ATTROUT   = 5,
    REG_OUTPUT    = 6, // TEXCRDOUT in SM2, OUTPUT in SM3
    REG_CONSTINT  = 7,
    REG_COLOROUT  = 8,
    REG_DEPTHOUT  = 9,
    REG_SAMPLER   = 10,
    REG_CONSTBOOL = 14,
    REG_LOOP      = 15,
    REG_MISCTYPE  = 17
};

enum SmUsage : uint32_t {
    USAGE_POSITION     = 0,
    USAGE_BLENDWEIGHT  = 1,
    USAGE_BLENDINDICES = 2,
    USAGE_NORMAL       = 3,
    USAGE_PSIZE        = 4,
    USAGE_TEXCOORD     = 5,
    USAGE_TANGENT      = 6,
    USAGE_BINORMAL     = 7,
    USAGE_TESSFACTOR   = 8,
    USAGE_POSITIONT    = 9,
    USAGE_COLOR        = 10,
    USAGE_FOG          = 11,
    USAGE_DEPTH        = 12,
    USAGE_SAMPLE       = 13
};

enum SmSamplerType : uint32_t {
    SAMP_UNKNOWN = 0,
    SAMP_2D      = 2,
    SAMP_CUBE    = 3,
    SAMP_VOLUME  = 4
};

enum SmSrcMod : uint32_t {
    SMOD_NONE   = 0,
    SMOD_NEG    = 1,
    SMOD_BIAS   = 2,
    SMOD_BIASNEG = 3,
    SMOD_SIGN   = 4,
    SMOD_SIGNNEG = 5,
    SMOD_COMP   = 6,
    SMOD_X2     = 7,
    SMOD_X2NEG  = 8,
    SMOD_DZ     = 9,
    SMOD_DW     = 10,
    SMOD_ABS    = 11,
    SMOD_ABSNEG = 12,
    SMOD_NOT    = 13
};

static inline uint32_t decode_reg_type(uint32_t tok) {
    return ((tok >> 28) & 0x7u) | (((tok >> 11) & 0x3u) << 3);
}

static inline uint32_t decode_reg_num(uint32_t tok) {
    return tok & 0x7FFu;
}

static inline bool decode_rel_addr(uint32_t tok) {
    return ((tok >> 13) & 0x1u) != 0;
}

static inline uint32_t decode_wmask(uint32_t tok) {
    return (tok >> 16) & 0xFu;
}

static inline uint32_t decode_dst_mod(uint32_t tok) {
    return (tok >> 20) & 0xFu;
}

static inline uint32_t decode_swizzle(uint32_t tok) {
    return (tok >> 16) & 0xFFu;
}

static inline uint32_t decode_src_mod(uint32_t tok) {
    return (tok >> 24) & 0xFu;
}

static inline void set_err(char *err_buf, size_t err_cap, const std::string &msg) {
    if (err_buf && err_cap > 0) {
        std::snprintf(err_buf, err_cap, "%s", msg.c_str());
    }
}

static inline uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static uint32_t fallback_sm2_op_dwords(uint32_t op) {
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

static std::string swizzle_str(uint32_t swiz, uint32_t mask = 0xFu) {
    static const char kComp[4] = {'x', 'y', 'z', 'w'};
    std::string s;
    for (uint32_t i = 0; i < 4; ++i) {
        if (mask & (1u << i)) {
            uint32_t c = (swiz >> (i * 2u)) & 0x3u;
            s.push_back(kComp[c]);
        }
    }
    return s;
}

static std::string wmask_str(uint32_t wmask) {
    static const char kComp[4] = {'x', 'y', 'z', 'w'};
    std::string s;
    for (uint32_t i = 0; i < 4; ++i) {
        if (wmask & (1u << i)) {
            s.push_back(kComp[i]);
        }
    }
    return s;
}

static bool semantic_to_user_loc(uint32_t usage, uint32_t uindex, uint32_t *out_loc) {
    if (usage == USAGE_COLOR && uindex < 2u) {
        *out_loc = GTA4_MTL_LOC_COLOR_BASE + uindex;
        return true;
    }
    if (usage == USAGE_TEXCOORD && uindex < 16u) {
        *out_loc = GTA4_MTL_LOC_TEXCOORD_BASE + uindex;
        return true;
    }
    if (usage == USAGE_FOG && uindex == 0u) {
        *out_loc = GTA4_MTL_LOC_FOG;
        return true;
    }
    return false;
}

static std::string format_hex_float(uint32_t bits) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "as_type<float>(0x%08Xu)", bits);
    return buf;
}

struct Operand {
    uint32_t token = 0;
    uint32_t rel_token = 0;
    bool has_rel = false;
    uint32_t rtype = 0;
    uint32_t rnum = 0;
};

struct Instruction {
    uint32_t op = 0;
    uint32_t spec = 0;
    bool predicated = false;
    std::vector<Operand> ops;
    uint32_t raw_imm[4] = {};
};

struct DefFloat {
    uint32_t idx = 0;
    uint32_t bits[4] = {};
};

struct DefInt {
    uint32_t idx = 0;
    int32_t vals[4] = {};
};

struct DefBool {
    uint32_t idx = 0;
    bool val = false;
};

struct DeclSemantic {
    bool declared = false;
    uint32_t usage = 0;
    uint32_t uindex = 0;
    bool centroid = false;
};

struct SamplerDecl {
    bool declared = false;
    uint32_t stype = SAMP_2D;
};

struct ParsedShader {
    bool is_ps = false;
    uint32_t major = 3;
    uint32_t minor = 0;
    uint32_t dword_len = 0;
    uint64_t hash64 = 0;

    uint32_t max_temp = 0;
    bool uses_temp = false;
    bool uses_a0 = false;
    bool uses_aL = false;
    bool uses_rel_const = false;
    bool uses_vpos = false;
    bool uses_vface = false;
    bool writes_depth = false;

    uint32_t input_mask = 0;
    uint32_t output_mask = 0;
    uint32_t sampler_mask = 0;
    uint32_t cube_sampler_mask = 0;
    uint32_t vol_sampler_mask = 0;
    uint32_t max_const_reg = 0;
    uint32_t vs_out_loc_mask = 0;
    uint32_t ps_in_loc_mask = 0;

    std::array<DeclSemantic, 16> in_decls{};
    std::array<DeclSemantic, 16> out_decls{};
    std::array<SamplerDecl, 16> samplers{};
    std::unordered_map<uint32_t, DefFloat> def_floats;
    std::unordered_map<uint32_t, DefInt> def_ints;
    std::unordered_map<uint32_t, DefBool> def_bools;
    std::vector<Instruction> insns;
};

static bool parse_bytecode(const uint32_t *bc,
                           uint32_t max_dwords,
                           int is_ps_arg,
                           ParsedShader &ps,
                           std::string &err) {
    if (!bc || max_dwords < 2) {
        err = "null or truncated bytecode";
        return false;
    }

    const uint32_t ver = bc[0];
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

    uint32_t i = 1;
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
                const uint32_t dcl_tok = bc[i + 1u];
                const uint32_t dst_tok = bc[i + 2u];
                const uint32_t rtype = decode_reg_type(dst_tok);
                const uint32_t rnum = decode_reg_num(dst_tok);
                const uint32_t usage = dcl_tok & 0x1Fu;
                const uint32_t uindex = (dcl_tok >> 16) & 0xFu;
                const uint32_t stype = (dcl_tok >> 27) & 0xFu;
                const bool centroid = ((dst_tok >> 20) & 0x4u) != 0;

                if (rtype == REG_INPUT && rnum < 16u) {
                    ps.in_decls[rnum] = {true, usage, uindex, centroid};
                    ps.input_mask |= (1u << rnum);
                } else if (rtype == REG_OUTPUT && rnum < 16u && !ps.is_ps) {
                    ps.out_decls[rnum] = {true, usage, uindex, false};
                } else if (rtype == REG_ADDR_TEX && rnum < 16u && ps.is_ps) {
                    // ps_2_0 t# texture coordinate input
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
        insn.op = op;
        insn.spec = (tok >> 16) & 0xFFu;
        insn.predicated = ((tok >> 28) & 0x1u) != 0;

        uint32_t p = i + 1u;
        const uint32_t end = i + 1u + size;
        while (p < end) {
            Operand opr;
            opr.token = bc[p++];
            opr.rtype = decode_reg_type(opr.token);
            opr.rnum = decode_reg_num(opr.token);
            if (decode_rel_addr(opr.token)) {
                if (p >= end) {
                    err = "truncated relative address token";
                    return false;
                }
                opr.has_rel = true;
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
            } else if (opr.rtype == REG_CONST) {
                if (opr.has_rel) {
                    ps.uses_rel_const = true;
                }
            }
            insn.ops.push_back(opr);
        }

        // Track dynamic c# reads (excluding inline def constants unless indexed relatively)
        for (size_t k = 0; k < insn.ops.size(); ++k) {
            const auto &opr = insn.ops[k];
            if (opr.rtype == REG_CONST) {
                if (opr.has_rel) {
                    ps.max_const_reg = GTA4_MTL_MAX_CONST_REGS;
                } else {
                    uint32_t span = 1u;
                    if (k == 2 && (op == OP_M4x4 || op == OP_M3x4)) span = 4u;
                    else if (k == 2 && (op == OP_M4x3 || op == OP_M3x3)) span = 3u;
                    else if (k == 2 && op == OP_M3x2) span = 2u;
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

    if (!ps.is_ps) {
        if (ps.major >= 3u) {
            for (uint32_t r = 0; r < 16u; ++r) {
                if (!ps.out_decls[r].declared) continue;
                uint32_t loc = 0;
                if (semantic_to_user_loc(ps.out_decls[r].usage, ps.out_decls[r].uindex, &loc)) {
                    ps.vs_out_loc_mask |= (1u << loc);
                }
            }
        } else {
            ps.vs_out_loc_mask |= (1u << 0) | (1u << 1);
            for (uint32_t r = 0; r < 8u; ++r) {
                if (ps.output_mask & (1u << r)) {
                    ps.vs_out_loc_mask |= (1u << (GTA4_MTL_LOC_TEXCOORD_BASE + r));
                }
            }
        }
    } else {
        if (ps.major >= 3u) {
            for (uint32_t r = 0; r < 16u; ++r) {
                if (!ps.in_decls[r].declared) continue;
                uint32_t loc = 0;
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
                    ps.ps_in_loc_mask |= (1u << (GTA4_MTL_LOC_TEXCOORD_BASE + r));
                }
            }
        }
    }

    return true;
}

class MslEmitter {
public:
    explicit MslEmitter(const ParsedShader &ps,
                        uint32_t dec3n_mask,
                        uint32_t ps_allowed_loc_mask,
                        bool disable_depth_out,
                        uint32_t ps_fp32_rt_mask = 0u)
        : ps_(ps),
          static_dec3n_mask_(dec3n_mask),
          ps_allowed_loc_mask_(ps_allowed_loc_mask),
          disable_depth_out_(disable_depth_out),
          ps_fp32_rt_mask_(ps_fp32_rt_mask) {}

    bool emit(std::string &out_msl, std::string &entry_name, std::string &err) {
        if (ps_.is_ps) {
            analyze_ps_fp16();
        }

        char ename[64];
        std::snprintf(ename, sizeof(ename), "%s_%016" PRIx64,
                      ps_.is_ps ? "ps" : "vs", ps_.hash64);
        entry_name = ename;

        std::ostringstream ss;
        ss << "#include <metal_stdlib>\n"
           << "using namespace metal;\n\n";

        if (ps_.is_ps) {
            ss << "constant uint kAlphaFunc [[function_constant("
               << GTA4_MTL_FC_ALPHA_FUNC << ")]];\n\n";
        }

        emit_sys_structs(ss);
        emit_helper_functions(ss);

        if (!ps_.is_ps) {
            if (!emit_vertex_shader(ss, entry_name, err)) return false;
        } else {
            if (!emit_pixel_shader(ss, entry_name, err)) return false;
        }

        out_msl = ss.str();
        return true;
    }

private:
    enum BankKind : uint8_t {
        BANK_FP32 = 0,
        BANK_FP16 = 1
    };

    struct RegDefSet {
        std::vector<uint16_t> defs;

        bool merge_from(const RegDefSet &other) {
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

        void add_def(uint16_t d) {
            auto it = std::lower_bound(defs.begin(), defs.end(), d);
            if (it == defs.end() || *it != d) {
                defs.insert(it, d);
            }
        }
    };

    struct ReadTempEntry {
        uint32_t reg = 0;
        std::array<RegDefSet, 4> comps{};
    };

    using StateGrid = std::vector<std::array<RegDefSet, 4>>;

    struct IfFrame {
        StateGrid pre_state;
        StateGrid then_state;
        bool has_else = false;
    };

    struct LoopFrame {
        size_t loop_insn_idx = 0;
        StateGrid pre_state;
        std::vector<StateGrid> break_states;
    };

    const ParsedShader &ps_;
    uint32_t static_dec3n_mask_;
    uint32_t ps_allowed_loc_mask_;
    bool disable_depth_out_;
    uint32_t ps_fp32_rt_mask_;
    int indent_ = 1;
    int tmp_id_ = 0;
    int loop_id_ = 0;

    // DualBank SSA FP16 analysis state (PS only)
    bool ps_use_fp16_ = false;
    uint32_t num_temps_ = 0;
    bool any_r_temp_ = false;
    bool any_hr_temp_ = false;
    std::vector<std::vector<ReadTempEntry>> insn_temp_reads_;
    std::vector<uint8_t> is_fp32_sink_def_;
    std::vector<std::array<uint8_t, 6>> is_fp32_sink_read_;
    std::vector<uint8_t> is_fp32_out_;
    std::vector<std::array<uint8_t, 4>> def_bank_;

    static void merge_state(StateGrid &dst, const StateGrid &src) {
        for (size_t r = 0; r < dst.size(); ++r) {
            for (size_t c = 0; c < 4; ++c) {
                dst[r][c].merge_from(src[r][c]);
            }
        }
    }

    const RegDefSet *find_rdef(size_t insn_idx, uint32_t rnum, uint32_t comp) const {
        if (insn_idx >= insn_temp_reads_.size() || comp >= 4u) return nullptr;
        for (const auto &e : insn_temp_reads_[insn_idx]) {
            if (e.reg == rnum) return &e.comps[comp];
        }
        return nullptr;
    }

    void snapshot_temp_read(size_t insn_idx, uint32_t rnum, const StateGrid &state) {
        if (rnum >= num_temps_) return;
        for (const auto &e : insn_temp_reads_[insn_idx]) {
            if (e.reg == rnum) return;
        }
        ReadTempEntry entry;
        entry.reg = rnum;
        entry.comps = state[rnum];
        insn_temp_reads_[insn_idx].push_back(std::move(entry));
    }

    static bool is_def_float_fp16_safe(const DefFloat &df, uint32_t swiz, uint32_t lane_mask) {
        for (uint32_t lane = 0; lane < 4u; ++lane) {
            if (!((lane_mask >> lane) & 1u)) continue;
            uint32_t sc = (swiz >> (lane * 2u)) & 0x3u;
            float v = 0.0f;
            std::memcpy(&v, &df.bits[sc], sizeof(v));
            if (std::isnan(v) || std::isinf(v)) return false;
            float av = std::fabs(v);
            if (av > 65504.0f || (av > 0.0f && av < 6.103515625e-5f)) {
                return false;
            }
        }
        return true;
    }

    bool is_ps_input_fp16(uint32_t rnum) const {
        if (!ps_.is_ps) return false;
        if (ps_.major >= 3u) {
            if (rnum < 16u && ps_.in_decls[rnum].declared) {
                uint32_t loc = 0;
                if (semantic_to_user_loc(ps_.in_decls[rnum].usage, ps_.in_decls[rnum].uindex, &loc)) {
                    return loc <= 1u;
                }
            }
            return false;
        }
        return rnum < 2u;
    }

    static uint32_t operand_needed_lanes(const Instruction &insn, size_t op_idx) {
        uint32_t lanes = 0xFu;
        switch (insn.op) {
            case OP_MOV: case OP_ADD: case OP_SUB: case OP_MUL: case OP_MAD:
            case OP_MIN: case OP_MAX: case OP_SLT: case OP_SGE: case OP_CMP:
            case OP_LRP: case OP_FRC: case OP_ABS: case OP_SGN: case OP_DSX: case OP_DSY:
                if (!insn.ops.empty()) {
                    uint32_t wm = decode_wmask(insn.ops[0].token);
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
                uint32_t wm = decode_wmask(insn.ops[0].token);
                lanes = (wm == 0xFu || wm == 0x7u) ? 0x7u : (wm != 0u ? wm : 0x7u);
                break;
            }
            case OP_TEXLD: case OP_TEXLDL: case OP_TEXLDD:
                lanes = 0xFu;
                break;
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

    static bool insn_has_dst(uint32_t op) {
        switch (op) {
            case OP_NOP: case OP_TEXKILL: case OP_IF: case OP_IFC:
            case OP_ELSE: case OP_ENDIF: case OP_REP: case OP_ENDREP:
            case OP_LOOP: case OP_ENDLOOP: case OP_BREAK: case OP_BREAKC:
                return false;
            default:
                return true;
        }
    }

    static bool is_inherent_fp32_math_op(uint32_t op) {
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

    static uint32_t matrix_rows_for_op(uint32_t op) {
        switch (op) {
            case OP_M4x4: case OP_M3x4: return 4u;
            case OP_M4x3: case OP_M3x3: return 3u;
            case OP_M3x2: return 2u;
            default: return 0u;
        }
    }

    bool is_operand_fp32(size_t insn_idx, size_t op_idx, uint32_t lane_mask) const {
        const Instruction &insn = ps_.insns[insn_idx];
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
                        if (is_fp32_out_[d]) return true;
                    }
                }
                return false;
            }
            case REG_INPUT:
                if (!is_ps_reg_allowed(REG_INPUT, opr.rnum)) return false;
                return !is_ps_input_fp16(opr.rnum);
            case REG_CONST: {
                if (opr.has_rel) return true;
                auto it = ps_.def_floats.find(opr.rnum);
                if (it == ps_.def_floats.end()) return true;
                const uint32_t swiz = decode_swizzle(opr.token);
                return !is_def_float_fp16_safe(it->second, swiz, lane_mask);
            }
            case REG_ADDR_TEX:
            case REG_MISCTYPE:
                return true;
            default:
                return false;
        }
    }

    void analyze_ps_fp16() {
        const size_t n_insns = ps_.insns.size();
        ps_use_fp16_ = false;
        any_r_temp_ = ps_.uses_temp;
        any_hr_temp_ = false;
        if (!ps_.is_ps || n_insns == 0) return;

        // Defensive fallback if REG_TEMP uses relative addressing or instruction count > 65535
        if (n_insns > 65535u) return;
        bool has_loops = false;
        uint32_t max_temp_needed = ps_.uses_temp ? (ps_.max_temp + 1u) : 0u;
        for (const auto &insn : ps_.insns) {
            if (insn.op == OP_REP || insn.op == OP_LOOP) has_loops = true;
            for (size_t k = 0; k < insn.ops.size(); ++k) {
                const auto &opr = insn.ops[k];
                if (opr.rtype == REG_TEMP && opr.has_rel) return;
                if (k == 2u && opr.rtype == REG_TEMP) {
                    uint32_t rows = matrix_rows_for_op(insn.op);
                    if (rows > 0u && opr.rnum + rows > max_temp_needed) {
                        max_temp_needed = opr.rnum + rows;
                    }
                }
            }
        }

        ps_use_fp16_ = true;
        num_temps_ = max_temp_needed;
        insn_temp_reads_.assign(n_insns, {});

        // 1. Reaching definitions (2 passes if loops present; 1 pass otherwise)
        const int num_passes = has_loops ? 2 : 1;
        std::vector<StateGrid> loop_backedge_state(n_insns);
        std::vector<uint8_t> loop_has_backedge(n_insns, 0u);

        for (int pass = 0; pass < num_passes; ++pass) {
            const bool record_reads = (pass == num_passes - 1);
            StateGrid cur_state(num_temps_);
            std::vector<IfFrame> if_stack;
            std::vector<LoopFrame> loop_stack;

            for (size_t i = 0; i < n_insns; ++i) {
                const auto &insn = ps_.insns[i];
                if (insn.op == OP_REP || insn.op == OP_LOOP) {
                    if (pass == 1 && loop_has_backedge[i]) {
                        merge_state(cur_state, loop_backedge_state[i]);
                    }
                    LoopFrame lf;
                    lf.loop_insn_idx = i;
                    lf.pre_state = cur_state;
                    loop_stack.push_back(std::move(lf));
                    continue;
                }
                if (insn.op == OP_ENDREP || insn.op == OP_ENDLOOP) {
                    if (!loop_stack.empty()) {
                        LoopFrame lf = std::move(loop_stack.back());
                        loop_stack.pop_back();
                        if (pass == 0) {
                            loop_backedge_state[lf.loop_insn_idx] = cur_state;
                            loop_has_backedge[lf.loop_insn_idx] = 1u;
                        }
                        merge_state(cur_state, lf.pre_state);
                        for (const auto &bs : lf.break_states) {
                            merge_state(cur_state, bs);
                        }
                    }
                    continue;
                }
                if (insn.op == OP_IF || insn.op == OP_IFC) {
                    if (record_reads && insn.op == OP_IFC) {
                        for (size_t k = 0; k < std::min<size_t>(2, insn.ops.size()); ++k) {
                            if (insn.ops[k].rtype == REG_TEMP) {
                                snapshot_temp_read(i, insn.ops[k].rnum, cur_state);
                            }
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
                        if_stack.back().has_else = true;
                        cur_state = if_stack.back().pre_state;
                    }
                    continue;
                }
                if (insn.op == OP_ENDIF) {
                    if (!if_stack.empty()) {
                        IfFrame fr = std::move(if_stack.back());
                        if_stack.pop_back();
                        if (fr.has_else) {
                            merge_state(cur_state, fr.then_state);
                        } else {
                            merge_state(cur_state, fr.pre_state);
                        }
                    }
                    continue;
                }
                if (insn.op == OP_BREAK) {
                    if (!loop_stack.empty()) {
                        loop_stack.back().break_states.push_back(cur_state);
                    }
                    continue;
                }
                if (insn.op == OP_BREAKC) {
                    if (record_reads) {
                        for (size_t k = 0; k < std::min<size_t>(2, insn.ops.size()); ++k) {
                            if (insn.ops[k].rtype == REG_TEMP) {
                                snapshot_temp_read(i, insn.ops[k].rnum, cur_state);
                            }
                        }
                    }
                    if (!loop_stack.empty()) {
                        loop_stack.back().break_states.push_back(cur_state);
                    }
                    continue;
                }
                if (insn.op == OP_TEXKILL) {
                    if (record_reads && !insn.ops.empty() && insn.ops[0].rtype == REG_TEMP) {
                        snapshot_temp_read(i, insn.ops[0].rnum, cur_state);
                    }
                    continue;
                }
                if (!insn_has_dst(insn.op)) {
                    continue;
                }

                // Snapshot source reads
                if (record_reads) {
                    for (size_t k = 1; k < insn.ops.size(); ++k) {
                        const auto &opr = insn.ops[k];
                        if (opr.rtype == REG_TEMP) {
                            uint32_t rows = (k == 2u) ? matrix_rows_for_op(insn.op) : 0u;
                            if (rows > 0u) {
                                for (uint32_t r = 0; r < rows; ++r) {
                                    snapshot_temp_read(i, opr.rnum + r, cur_state);
                                }
                            } else {
                                snapshot_temp_read(i, opr.rnum, cur_state);
                            }
                        }
                    }
                }

                // Update reaching defs for destination REG_TEMP
                if (!insn.ops.empty() && insn.ops[0].rtype == REG_TEMP && !insn.ops[0].has_rel) {
                    const uint32_t r = insn.ops[0].rnum;
                    const uint32_t wm = decode_wmask(insn.ops[0].token);
                    const bool in_loop = !loop_stack.empty();
                    if (r < num_temps_) {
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

        // 2. Seed and propagate strict FP32_SINK backward taint
        is_fp32_sink_def_.assign(n_insns, 0u);
        is_fp32_sink_read_.assign(n_insns, {{0, 0, 0, 0, 0, 0}});

        for (size_t i = 0; i < n_insns; ++i) {
            const auto &insn = ps_.insns[i];
            if (insn.op == OP_IFC || insn.op == OP_BREAKC || insn.op == OP_TEXKILL) {
                for (size_t k = 0; k < std::min<size_t>(insn.ops.size(), 6u); ++k) {
                    is_fp32_sink_read_[i][k] = 1u;
                }
                continue;
            }
            if (!insn_has_dst(insn.op) || insn.ops.empty()) continue;

            const Operand &dst = insn.ops[0];
            if (dst.rtype == REG_DEPTHOUT) {
                is_fp32_sink_def_[i] = 1u;
            } else if (dst.rtype == REG_COLOROUT && dst.rnum < 4u &&
                       ((ps_fp32_rt_mask_ >> dst.rnum) & 1u) != 0u) {
                is_fp32_sink_def_[i] = 1u;
            } else if (insn.predicated) {
                is_fp32_sink_def_[i] = 1u;
            }

            if (insn.op == OP_TEXLD || insn.op == OP_TEXLDL || insn.op == OP_TEXLDD) {
                for (size_t k = 1; k < std::min<size_t>(insn.ops.size(), 6u); ++k) {
                    if (k != 2u) is_fp32_sink_read_[i][k] = 1u;
                }
            } else if (is_inherent_fp32_math_op(insn.op)) {
                for (size_t k = 1; k < std::min<size_t>(insn.ops.size(), 6u); ++k) {
                    is_fp32_sink_read_[i][k] = 1u;
                }
            }
        }

        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 0; i < n_insns; ++i) {
                const auto &insn = ps_.insns[i];
                if (is_fp32_sink_def_[i] && insn_has_dst(insn.op)) {
                    for (size_t k = 1; k < std::min<size_t>(insn.ops.size(), 6u); ++k) {
                        if (!(insn.op == OP_TEXLD || insn.op == OP_TEXLDL || insn.op == OP_TEXLDD) || k != 2u) {
                            if (!is_fp32_sink_read_[i][k]) {
                                is_fp32_sink_read_[i][k] = 1u;
                                changed = true;
                            }
                        }
                    }
                }
                for (size_t k = 0; k < std::min<size_t>(insn.ops.size(), 6u); ++k) {
                    if (!is_fp32_sink_read_[i][k]) continue;
                    if (k == 0u && insn_has_dst(insn.op)) continue;
                    const Operand &opr = insn.ops[k];
                    if (opr.rtype != REG_TEMP) continue;

                    const uint32_t lanes = operand_needed_lanes(insn, k);
                    const uint32_t swiz = (insn.op == OP_TEXKILL) ? 0xE4u : decode_swizzle(opr.token);
                    const uint32_t rows = (k == 2u) ? matrix_rows_for_op(insn.op) : 1u;
                    const uint32_t n_regs = (rows > 0u) ? rows : 1u;
                    for (uint32_t r_off = 0; r_off < n_regs; ++r_off) {
                        for (uint32_t lane = 0; lane < 4u; ++lane) {
                            if (!((lanes >> lane) & 1u)) continue;
                            const uint32_t sc = (swiz >> (lane * 2u)) & 0x3u;
                            const RegDefSet *rds = find_rdef(i, opr.rnum + r_off, sc);
                            if (!rds) continue;
                            for (uint16_t d : rds->defs) {
                                if (!is_fp32_sink_def_[d]) {
                                    is_fp32_sink_def_[d] = 1u;
                                    changed = true;
                                }
                            }
                        }
                    }
                }
            }
        }

        // 3. Forward FP32_SRC propagation fixed point
        is_fp32_out_.assign(n_insns, 0u);
        changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 0; i < n_insns; ++i) {
                const auto &insn = ps_.insns[i];
                if (!insn_has_dst(insn.op) || insn.ops.empty()) continue;

                const uint32_t dmod = decode_dst_mod(insn.ops[0].token);
                const bool has_sat = (dmod & 0x1u) != 0u;
                const bool has_pp = (dmod & 0x2u) != 0u;

                bool out_fp32 = false;
                if (is_fp32_sink_def_[i]) {
                    out_fp32 = true;
                } else if (insn.op == OP_TEXLD || insn.op == OP_TEXLDL || insn.op == OP_TEXLDD) {
                    out_fp32 = !(has_pp || has_sat);
                } else if (is_inherent_fp32_math_op(insn.op)) {
                    out_fp32 = !has_pp;
                } else if (has_pp || has_sat) {
                    out_fp32 = false;
                } else if (insn.op == OP_SLT || insn.op == OP_SGE ||
                           insn.op == OP_FRC || insn.op == OP_SGN) {
                    out_fp32 = false;
                } else if (insn.op == OP_CMP) {
                    const uint32_t l2 = operand_needed_lanes(insn, 2);
                    const uint32_t l3 = operand_needed_lanes(insn, 3);
                    out_fp32 = (insn.ops.size() > 2u && is_operand_fp32(i, 2, l2)) ||
                               (insn.ops.size() > 3u && is_operand_fp32(i, 3, l3));
                } else {
                    for (size_t k = 1; k < insn.ops.size(); ++k) {
                        if (insn.op == OP_SINCOS && k > 1u) break;
                        const uint32_t lanes = operand_needed_lanes(insn, k);
                        if (is_operand_fp32(i, k, lanes)) {
                            out_fp32 = true;
                            break;
                        }
                    }
                }

                const uint8_t v = out_fp32 ? 1u : 0u;
                if (is_fp32_out_[i] != v) {
                    is_fp32_out_[i] = v;
                    changed = true;
                }
            }
        }

        // 4. Bank-unification Union-Find over (def_insn, comp)
        const size_t uf_n = n_insns * 4u;
        std::vector<uint32_t> uf_parent(uf_n);
        std::vector<uint8_t> uf_fp32(uf_n, 0u);
        for (size_t i = 0; i < n_insns; ++i) {
            for (size_t c = 0; c < 4u; ++c) {
                const size_t id = i * 4u + c;
                uf_parent[id] = static_cast<uint32_t>(id);
                uf_fp32[id] = is_fp32_out_[i];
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
            uint32_t ra = uf_find(a);
            uint32_t rb = uf_find(b);
            if (ra != rb) {
                uf_parent[rb] = ra;
                uf_fp32[ra] = static_cast<uint8_t>(uf_fp32[ra] | uf_fp32[rb]);
            }
        };

        for (size_t i = 0; i < n_insns; ++i) {
            const auto &insn = ps_.insns[i];
            const size_t start_k = insn_has_dst(insn.op) ? 1u : 0u;
            for (size_t k = start_k; k < insn.ops.size(); ++k) {
                if (insn.op == OP_SINCOS && k > 1u) break;
                const Operand &opr = insn.ops[k];
                if (opr.rtype != REG_TEMP) continue;

                const uint32_t lanes = operand_needed_lanes(insn, k);
                const uint32_t swiz = (insn.op == OP_TEXKILL) ? 0xE4u : decode_swizzle(opr.token);
                const uint32_t rows = (k == 2u) ? matrix_rows_for_op(insn.op) : 1u;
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

        def_bank_.assign(n_insns, {{BANK_FP32, BANK_FP32, BANK_FP32, BANK_FP32}});
        any_r_temp_ = false;
        any_hr_temp_ = false;
        for (size_t i = 0; i < n_insns; ++i) {
            const auto &insn = ps_.insns[i];
            if (!insn_has_dst(insn.op) || insn.ops.empty()) continue;
            if (insn.ops[0].rtype != REG_TEMP || insn.ops[0].has_rel) continue;
            const uint32_t wm = decode_wmask(insn.ops[0].token);
            for (uint32_t c = 0; c < 4u; ++c) {
                if (!((wm >> c) & 1u)) continue;
                const uint32_t root = uf_find(static_cast<uint32_t>(i) * 4u + c);
                if (uf_fp32[root]) {
                    def_bank_[i][c] = BANK_FP32;
                    any_r_temp_ = true;
                } else {
                    def_bank_[i][c] = BANK_FP16;
                    any_hr_temp_ = true;
                }
            }
        }
    }

    std::string indent_str() const {
        return std::string(static_cast<size_t>(std::max(0, indent_) * 4), ' ');
    }

    std::string next_tmp(const char *prefix = "_t") {
        return std::string(prefix) + std::to_string(tmp_id_++);
    }

    void emit_sys_structs(std::ostringstream &ss) {
        if (!ps_.is_ps) {
            ss << "struct VsSysUniforms {\n"
               << "    float2 inv_vp;\n"
               << "    float2 _pad0;\n"
               << "    uint bool_mask;\n"
               << "    uint dec3n_attr_mask;\n"
               << "    uint2 _pad1;\n"
               << "    int4 vs_i[16];\n"
               << "};\n\n";
        } else {
            ss << "struct PsSysUniforms {\n"
               << "    float alpha_ref;\n"
               << "    uint bool_mask;\n"
               << "    uint sampler_dref_mask;\n"
               << "    uint sampler_proj_mask;\n"
               << "    int4 ps_i[16];\n"
               << "    float2 vpos_scale;\n"
               << "    float2 _pad_vpos;\n"
               << "};\n\n";
        }
    }

    void emit_helper_functions(std::ostringstream &ss) {
        ss << "static inline float4 d3d9_nrm(float4 v) {\n"
           << "    float len2 = dot(v.xyz, v.xyz);\n"
           << "    float inv = (len2 > 0.0f) ? rsqrt(len2) : 0.0f;\n"
           << "    return float4(v.xyz * inv, 1.0f);\n"
           << "}\n"
           << "static inline float4 d3d9_lit(float4 v) {\n"
           << "    float ndotl = max(v.x, 0.0f);\n"
           << "    float spec = (v.x > 0.0f) ? pow(max(v.y, 0.0f), clamp(v.w, -128.0f, 128.0f)) : 0.0f;\n"
           << "    return float4(1.0f, ndotl, spec, 1.0f);\n"
           << "}\n";

        if (ps_.uses_rel_const && !ps_.def_floats.empty()) {
            ss << "static inline float4 d3d9_read_c(constant float4 *c_buf, int idx) {\n"
               << "    switch (idx) {\n";
            // Deterministic sorted order
            std::vector<uint32_t> keys;
            keys.reserve(ps_.def_floats.size());
            for (const auto &kv : ps_.def_floats) keys.push_back(kv.first);
            std::sort(keys.begin(), keys.end());
            for (uint32_t k : keys) {
                const auto &df = ps_.def_floats.at(k);
                ss << "        case " << k << ": return float4("
                   << format_hex_float(df.bits[0]) << ", "
                   << format_hex_float(df.bits[1]) << ", "
                   << format_hex_float(df.bits[2]) << ", "
                   << format_hex_float(df.bits[3]) << ");\n";
            }
            ss << "        default: return c_buf[clamp(idx, 0, "
               << (GTA4_MTL_MAX_CONST_REGS - 1u) << ")];\n"
               << "    }\n"
               << "}\n";
        }
        ss << "\n";
    }

    std::string emit_const_read(uint32_t base, const Operand *rel_from) const {
        if (rel_from && rel_from->has_rel) {
            const uint32_t rel_rt = decode_reg_type(rel_from->rel_token);
            const uint32_t rel_sw = decode_swizzle(rel_from->rel_token);
            std::string idx_expr = (rel_rt == REG_LOOP)
                ? std::string("aL")
                : (std::string("a0.") + swizzle_str(rel_sw, 0x1u));
            std::string full_idx = std::to_string(base) + " + " + idx_expr;
            if (!ps_.def_floats.empty()) {
                return "d3d9_read_c(c_buf, " + full_idx + ")";
            }
            return "c_buf[clamp(" + full_idx + ", 0, " +
                   std::to_string(GTA4_MTL_MAX_CONST_REGS - 1u) + ")]";
        }
        auto it = ps_.def_floats.find(base);
        if (it != ps_.def_floats.end()) {
            const auto &df = it->second;
            return "float4(" + format_hex_float(df.bits[0]) + ", " +
                   format_hex_float(df.bits[1]) + ", " +
                   format_hex_float(df.bits[2]) + ", " +
                   format_hex_float(df.bits[3]) + ")";
        }
        return "c_buf[" + std::to_string(std::min(base, GTA4_MTL_MAX_CONST_REGS - 1u)) + "]";
    }

    std::string emit_const_read_offset(uint32_t base, uint32_t offset, const Operand *rel_from) const {
        return emit_const_read(base + offset, rel_from);
    }

    std::string emit_int_const(uint32_t idx) const {
        auto it = ps_.def_ints.find(idx);
        if (it != ps_.def_ints.end()) {
            const auto &di = it->second;
            return "int4(" + std::to_string(di.vals[0]) + ", " +
                   std::to_string(di.vals[1]) + ", " +
                   std::to_string(di.vals[2]) + ", " +
                   std::to_string(di.vals[3]) + ")";
        }
        if (ps_.is_ps) {
            return "psSys.ps_i[" + std::to_string(idx & 0xFu) + "]";
        }
        return "vsSys.vs_i[" + std::to_string(idx & 0xFu) + "]";
    }

    std::string emit_bool_const(uint32_t idx) const {
        auto it = ps_.def_bools.find(idx);
        if (it != ps_.def_bools.end()) {
            return it->second.val ? "true" : "false";
        }
        const char *sys = ps_.is_ps ? "psSys" : "vsSys";
        return "(((" + std::string(sys) + ".bool_mask >> " +
               std::to_string(idx & 0x1Fu) + "u) & 1u) != 0u)";
    }

    bool is_ps_reg_allowed(uint32_t rtype, uint32_t rnum) const {
        if (!ps_.is_ps) return true;
        if (ps_.major >= 3u) {
            if (rtype == REG_INPUT && rnum < 16u && ps_.in_decls[rnum].declared) {
                uint32_t loc = 0;
                if (semantic_to_user_loc(ps_.in_decls[rnum].usage, ps_.in_decls[rnum].uindex, &loc)) {
                    return ((ps_allowed_loc_mask_ >> loc) & 1u) != 0u;
                }
            }
            return false;
        } else {
            if (rtype == REG_INPUT && rnum < 2u) {
                return ((ps_allowed_loc_mask_ >> rnum) & 1u) != 0u;
            }
            if (rtype == REG_ADDR_TEX && rnum < 8u) {
                uint32_t loc = GTA4_MTL_LOC_TEXCOORD_BASE + rnum;
                return ((ps_allowed_loc_mask_ >> loc) & 1u) != 0u;
            }
            return false;
        }
    }

    std::string reg_base_expr(uint32_t rtype, uint32_t rnum, const Operand *rel_from = nullptr) const {
        switch (rtype) {
            case REG_TEMP:
                return "r[" + std::to_string(rnum) + "]";
            case REG_INPUT:
                if (!ps_.is_ps) return "v_" + std::to_string(rnum);
                if (!is_ps_reg_allowed(REG_INPUT, rnum)) return "float4(0.0f, 0.0f, 0.0f, 1.0f)";
                return "in.v_" + std::to_string(rnum);
            case REG_CONST:
                return emit_const_read(rnum, rel_from);
            case REG_ADDR_TEX:
                if (!ps_.is_ps) return "a0";
                if (!is_ps_reg_allowed(REG_ADDR_TEX, rnum)) return "float4(0.0f, 0.0f, 0.0f, 1.0f)";
                return "in.t_" + std::to_string(rnum);
            case REG_RASTOUT:
                if (rnum == 0u) return "o_pos";
                if (rnum == 1u) return "o_fog";
                return "o_pts";
            case REG_ATTROUT:
                return "o_d" + std::to_string(rnum);
            case REG_OUTPUT:
                return "o_" + std::to_string(rnum);
            case REG_COLOROUT:
                return "oC_" + std::to_string(rnum);
            case REG_DEPTHOUT:
                return "oDepth";
            case REG_MISCTYPE:
                if (rnum == 0u) return "float4(floor(in.pos.xy * psSys.vpos_scale), 0.0f, 1.0f)";
                if (rnum == 1u) return "float4(in.front_facing ? 1.0f : -1.0f)";
                return "float4(0.0f)";
            default:
                return "float4(0.0f)";
        }
    }

    static std::string cast_vec_expr(const std::string &expr, size_t n_comps, bool to_fp16) {
        const char *pfx = to_fp16 ? "half" : "float";
        if (n_comps == 1u) return std::string(pfx) + "(" + expr + ")";
        return std::string(pfx) + std::to_string(n_comps) + "(" + expr + ")";
    }

    static std::string apply_smod(const std::string &expr, uint32_t smod, bool is_fp16) {
        const char *c05 = is_fp16 ? "0.5h" : "0.5f";
        const char *c10 = is_fp16 ? "1.0h" : "1.0f";
        const char *c20 = is_fp16 ? "2.0h" : "2.0f";
        switch (smod) {
            case SMOD_NONE:    return expr;
            case SMOD_NEG:     return "(-(" + expr + "))";
            case SMOD_BIAS:    return "((" + expr + ") - " + c05 + ")";
            case SMOD_BIASNEG: return "(-((" + expr + ") - " + c05 + "))";
            case SMOD_SIGN:    return "(((" + expr + ") - " + c05 + ") * " + c20 + ")";
            case SMOD_SIGNNEG: return "(-(((" + expr + ") - " + c05 + ") * " + c20 + "))";
            case SMOD_COMP:    return "(" + std::string(c10) + " - (" + expr + "))";
            case SMOD_X2:      return "((" + expr + ") * " + c20 + ")";
            case SMOD_X2NEG:   return "(-((" + expr + ") * " + c20 + "))";
            case SMOD_DZ:      return "((" + expr + ") / (" + expr + ").z)";
            case SMOD_DW:      return "((" + expr + ") / (" + expr + ").w)";
            case SMOD_ABS:     return "abs(" + expr + ")";
            case SMOD_ABSNEG:  return "(-abs(" + expr + "))";
            case SMOD_NOT:     return "(" + std::string(c10) + " - (" + expr + "))";
            default:           return expr;
        }
    }

    std::string emit_temp_src_vec4(size_t insn_idx,
                                    uint32_t rnum,
                                    uint32_t swiz,
                                    uint32_t needed_lanes,
                                    bool want_fp16) const {
        static const char kComp[4] = {'x', 'y', 'z', 'w'};
        if (!ps_use_fp16_) {
            std::string expr = "r[" + std::to_string(rnum) + "]";
            if (swiz != 0xE4u) {
                expr = "(" + expr + ")." + swizzle_str(swiz, 0xFu);
            }
            return expr;
        }

        // Determine bank of each needed lane
        int lane_state[4] = {-1, -1, -1, -1}; // -1=unused, 0=zero, 1=fp32, 2=fp16
        bool any_fp32 = false, any_fp16 = false, any_zero = false;
        for (uint32_t lane = 0; lane < 4u; ++lane) {
            if (!((needed_lanes >> lane) & 1u)) continue;
            const uint32_t sc = (swiz >> (lane * 2u)) & 0x3u;
            const RegDefSet *rds = find_rdef(insn_idx, rnum, sc);
            if (!rds || rds->defs.empty()) {
                lane_state[lane] = 0;
                any_zero = true;
            } else {
                const uint8_t bk = def_bank_[rds->defs[0]][sc];
                if (bk == BANK_FP16) {
                    lane_state[lane] = 2;
                    any_fp16 = true;
                } else {
                    lane_state[lane] = 1;
                    any_fp32 = true;
                }
            }
        }

        if (!any_fp32 && !any_fp16) {
            return want_fp16 ? "half4(0.0h)" : "float4(0.0f)";
        }
        if (any_fp16 && !any_fp32 && !any_zero) {
            std::string expr = "hr[" + std::to_string(rnum) + "]";
            if (swiz != 0xE4u) expr = "(" + expr + ")." + swizzle_str(swiz, 0xFu);
            return want_fp16 ? expr : ("float4(" + expr + ")");
        }
        if (any_fp32 && !any_fp16 && !any_zero) {
            std::string expr = "r[" + std::to_string(rnum) + "]";
            if (swiz != 0xE4u) expr = "(" + expr + ")." + swizzle_str(swiz, 0xFu);
            return want_fp16 ? ("half4(" + expr + ")") : expr;
        }

        std::string elems[4];
        const std::string rs = std::to_string(rnum);
        for (uint32_t lane = 0; lane < 4u; ++lane) {
            if (lane_state[lane] <= 0) {
                elems[lane] = want_fp16 ? "0.0h" : "0.0f";
            } else {
                const uint32_t sc = (swiz >> (lane * 2u)) & 0x3u;
                if (lane_state[lane] == 2) {
                    std::string e = "hr[" + rs + "]." + kComp[sc];
                    elems[lane] = want_fp16 ? e : ("float(" + e + ")");
                } else {
                    std::string e = "r[" + rs + "]." + kComp[sc];
                    elems[lane] = want_fp16 ? ("half(" + e + ")") : e;
                }
            }
        }
        return std::string(want_fp16 ? "half4(" : "float4(") +
               elems[0] + ", " + elems[1] + ", " + elems[2] + ", " + elems[3] + ")";
    }

    std::string emit_src_ctx(size_t insn_idx,
                             const Operand &opr,
                             uint32_t needed_lanes = 0xFu,
                             bool want_fp16 = false) const {
        const uint32_t swiz = decode_swizzle(opr.token);
        const uint32_t smod = decode_src_mod(opr.token);
        std::string expr;

        if (ps_.is_ps && ps_use_fp16_ && opr.rtype == REG_TEMP) {
            expr = emit_temp_src_vec4(insn_idx, opr.rnum, swiz, needed_lanes, want_fp16);
            return apply_smod(expr, smod, want_fp16);
        }

        if (ps_.is_ps && opr.rtype == REG_INPUT) {
            const bool allowed = is_ps_reg_allowed(REG_INPUT, opr.rnum);
            if (!allowed) {
                expr = want_fp16 ? "half4(0.0h, 0.0h, 0.0h, 1.0h)"
                                 : "float4(0.0f, 0.0f, 0.0f, 1.0f)";
                return apply_smod(expr, smod, want_fp16);
            }
            const bool in_fp16 = is_ps_input_fp16(opr.rnum);
            expr = "in.v_" + std::to_string(opr.rnum);
            if (swiz != 0xE4u) {
                expr = "(" + expr + ")." + swizzle_str(swiz, 0xFu);
            }
            if (in_fp16 != want_fp16) {
                expr = std::string(want_fp16 ? "half4(" : "float4(") + expr + ")";
            }
            return apply_smod(expr, smod, want_fp16);
        }

        expr = reg_base_expr(opr.rtype, opr.rnum, &opr);
        if (swiz != 0xE4u) {
            expr = "(" + expr + ")." + swizzle_str(swiz, 0xFu);
        }
        if (want_fp16) {
            expr = "half4(" + expr + ")";
        }
        return apply_smod(expr, smod, want_fp16);
    }

    std::string emit_src(const Operand &opr, uint32_t mask = 0xFu) const {
        std::string expr = reg_base_expr(opr.rtype, opr.rnum, &opr);
        const uint32_t swiz = decode_swizzle(opr.token);
        if (swiz != 0xE4u || mask != 0xFu) {
            expr = "(" + expr + ")." + swizzle_str(swiz, mask);
        }
        return apply_smod(expr, decode_src_mod(opr.token), false);
    }

    static const char *shift_scale_literal(uint32_t shift, bool is_fp16) {
        switch (shift) {
            case 1u:  return is_fp16 ? "2.0h" : "2.0f";
            case 2u:  return is_fp16 ? "4.0h" : "4.0f";
            case 3u:  return is_fp16 ? "8.0h" : "8.0f";
            case 15u: return is_fp16 ? "0.5h" : "0.5f";
            case 14u: return is_fp16 ? "0.25h" : "0.25f";
            case 13u: return is_fp16 ? "0.125h" : "0.125f";
            default:  return nullptr;
        }
    }

    void emit_dst_assign_ctx(std::ostringstream &ss,
                             size_t insn_idx,
                             const Operand &dst,
                             const std::string &rhs_vec4,
                             bool rhs_is_fp16) {
        const uint32_t wmask = decode_wmask(dst.token);
        if (wmask == 0u) return;

        std::string rhs = rhs_vec4;
        const uint32_t dmod = decode_dst_mod(dst.token);
        const uint32_t shift = (dst.token >> 24) & 0xFu;
        if (const char *sc = shift_scale_literal(shift, rhs_is_fp16)) {
            rhs = "((" + rhs + ") * " + sc + ")";
        }
        if (dmod & 0x1u) {
            rhs = "saturate(" + rhs + ")";
        }

        if (ps_.is_ps && dst.rtype == REG_COLOROUT) {
            const bool rt_fp32 = (dst.rnum < 4u) && (((ps_fp32_rt_mask_ >> dst.rnum) & 1u) != 0u);
            const bool dst_fp16 = !rt_fp32;
            const std::string base = reg_base_expr(dst.rtype, dst.rnum);
            if (wmask == 0xFu) {
                std::string val = (rhs_is_fp16 == dst_fp16) ? rhs : cast_vec_expr(rhs, 4u, dst_fp16);
                ss << indent_str() << base << " = " << val << ";\n";
            } else {
                const std::string m = wmask_str(wmask);
                std::string slice = "(" + rhs + ")." + m;
                if (rhs_is_fp16 != dst_fp16) slice = cast_vec_expr(slice, m.size(), dst_fp16);
                ss << indent_str() << base << "." << m << " = " << slice << ";\n";
            }
            return;
        }

        if (ps_.is_ps && ps_use_fp16_ && dst.rtype == REG_TEMP && !dst.has_rel) {
            uint32_t r_mask = 0u;
            uint32_t hr_mask = 0u;
            for (uint32_t c = 0; c < 4u; ++c) {
                if (!((wmask >> c) & 1u)) continue;
                if (def_bank_[insn_idx][c] == BANK_FP16) hr_mask |= (1u << c);
                else r_mask |= (1u << c);
            }

            const std::string rs = std::to_string(dst.rnum);
            if (r_mask != 0u && hr_mask != 0u) {
                const std::string sp = next_tmp("_sp");
                ss << indent_str() << (rhs_is_fp16 ? "half4 " : "float4 ")
                   << sp << " = " << rhs << ";\n";
                const std::string rm = wmask_str(r_mask);
                const std::string hrm = wmask_str(hr_mask);
                std::string r_slice = sp + "." + rm;
                if (rhs_is_fp16) r_slice = cast_vec_expr(r_slice, rm.size(), false);
                std::string hr_slice = sp + "." + hrm;
                if (!rhs_is_fp16) hr_slice = cast_vec_expr(hr_slice, hrm.size(), true);
                ss << indent_str() << "r[" << rs << "]." << rm << " = " << r_slice << ";\n";
                ss << indent_str() << "hr[" << rs << "]." << hrm << " = " << hr_slice << ";\n";
            } else {
                const bool dst_fp16 = (hr_mask != 0u);
                const std::string base = std::string(dst_fp16 ? "hr[" : "r[") + rs + "]";
                if (wmask == 0xFu) {
                    std::string val = (rhs_is_fp16 == dst_fp16) ? rhs : cast_vec_expr(rhs, 4u, dst_fp16);
                    ss << indent_str() << base << " = " << val << ";\n";
                } else {
                    const std::string m = wmask_str(wmask);
                    std::string slice = "(" + rhs + ")." + m;
                    if (rhs_is_fp16 != dst_fp16) slice = cast_vec_expr(slice, m.size(), dst_fp16);
                    ss << indent_str() << base << "." << m << " = " << slice << ";\n";
                }
            }
            return;
        }

        const std::string base = reg_base_expr(dst.rtype, dst.rnum);
        if (wmask == 0xFu) {
            std::string val = rhs_is_fp16 ? cast_vec_expr(rhs, 4u, false) : rhs;
            ss << indent_str() << base << " = " << val << ";\n";
        } else {
            const std::string m = wmask_str(wmask);
            std::string slice = "(" + rhs + ")." + m;
            if (rhs_is_fp16) slice = cast_vec_expr(slice, m.size(), false);
            ss << indent_str() << base << "." << m << " = " << slice << ";\n";
        }
    }

    void emit_sampler_params(std::ostringstream &ss, bool trailing_comma) const {
        bool first = true;
        for (uint32_t s = 0; s < 16u; ++s) {
            if (!(ps_.sampler_mask & (1u << s))) continue;
            if (!first) ss << ",\n";
            first = false;
            const char *ty = "texture2d<float>";
            if (ps_.samplers[s].stype == SAMP_CUBE) ty = "texturecube<float>";
            else if (ps_.samplers[s].stype == SAMP_VOLUME) ty = "texture3d<float>";
            ss << "    " << ty << " tex_s" << s << " [[texture(" << s << ")]],\n"
               << "    sampler samp_s" << s << " [[sampler(" << s << ")]]";
        }
        if (!first && trailing_comma) ss << ",\n";
    }

    bool emit_vertex_shader(std::ostringstream &ss, const std::string &entry_name, std::string &err) {
        // VsIn
        ss << "struct VsIn {\n";
        for (uint32_t i = 0; i < 16u; ++i) {
            if (ps_.input_mask & (1u << i)) {
                ss << "    float4 v_" << i << " [[attribute(" << i << ")]];\n";
            }
        }
        ss << "};\n\n";

        // VsOut
        ss << "struct VsOut {\n"
           << "    float4 pos [[position]];\n";
        bool has_psize = false;
        if (ps_.major >= 3u) {
            for (uint32_t i = 0; i < 16u; ++i) {
                if (!ps_.out_decls[i].declared) continue;
                const uint32_t u = ps_.out_decls[i].usage;
                const uint32_t ui = ps_.out_decls[i].uindex;
                if (u == USAGE_POSITION && ui == 0u) continue;
                if (u == USAGE_PSIZE && ui == 0u) {
                    if (!has_psize) {
                        ss << "    float psize [[point_size]];\n";
                        has_psize = true;
                    }
                    continue;
                }
                uint32_t loc = 0;
                if (semantic_to_user_loc(u, ui, &loc)) {
                    const char *ty = (loc <= 1u) ? "half4" : "float4";
                    ss << "    " << ty << " attr_" << loc << " [[user(loc" << loc << ")]];\n";
                }
            }
        } else {
            // vs_2_0 outputs
            ss << "    half4 attr_0 [[user(loc0)]];\n"
               << "    half4 attr_1 [[user(loc1)]];\n";
            for (uint32_t i = 0; i < 8u; ++i) {
                if (ps_.output_mask & (1u << i)) {
                    uint32_t loc = GTA4_MTL_LOC_TEXCOORD_BASE + i;
                    ss << "    float4 attr_" << loc << " [[user(loc" << loc << ")]];\n";
                }
            }
        }
        ss << "};\n\n";

        // Signature
        ss << "vertex VsOut " << entry_name << "(\n"
           << "    VsIn in [[stage_in]],\n"
           << "    constant VsSysUniforms &vsSys [[buffer(" << GTA4_MTL_BUF_SYS_UNIFORMS << ")]],\n"
           << "    constant float4 *c_buf [[buffer(" << GTA4_MTL_BUF_CONST_FLOAT << ")]]";
        if (ps_.sampler_mask != 0u) {
            ss << ",\n";
            emit_sampler_params(ss, false);
        }
        ss << "\n) {\n";

        // Locals & DEC3N fixup
        for (uint32_t i = 0; i < 16u; ++i) {
            if (ps_.input_mask & (1u << i)) {
                ss << "    float4 v_" << i << " = in.v_" << i << ";\n";
                if ((static_dec3n_mask_ >> i) & 1u) {
                    ss << "    v_" << i << ".w = 1.0f;\n";
                } else {
                    ss << "    v_" << i << ".w = (((vsSys.dec3n_attr_mask >> " << i
                       << "u) & 1u) != 0u) ? 1.0f : v_" << i << ".w;\n";
                }
            }
        }
        if (ps_.uses_temp) {
            ss << "    float4 r[" << (ps_.max_temp + 1u) << "] = {float4(0.0f)};\n";
        }
        if (ps_.uses_a0) {
            ss << "    int4 a0 = int4(0);\n";
        }
        if (ps_.uses_aL) {
            ss << "    int aL = 0;\n";
        }

        if (ps_.major >= 3u) {
            for (uint32_t i = 0; i < 16u; ++i) {
                if (ps_.out_decls[i].declared || (ps_.output_mask & (1u << i))) {
                    ss << "    float4 o_" << i << " = float4(0.0f);\n";
                }
            }
        } else {
            ss << "    float4 o_pos = float4(0.0f);\n"
               << "    float4 o_fog = float4(0.0f);\n"
               << "    float4 o_pts = float4(1.0f);\n"
               << "    float4 o_d0 = float4(0.0f);\n"
               << "    float4 o_d1 = float4(0.0f);\n";
            for (uint32_t i = 0; i < 8u; ++i) {
                if (ps_.output_mask & (1u << i)) {
                    ss << "    float4 o_" << i << " = float4(0.0f);\n";
                }
            }
        }

        if (!emit_body(ss, err)) return false;

        // Output epilog (no NDC Y-flip; half-pixel offset via active viewport)
        ss << "    VsOut out = {};\n";
        if (ps_.major >= 3u) {
            bool pos_written = false;
            for (uint32_t i = 0; i < 16u; ++i) {
                if (!ps_.out_decls[i].declared) continue;
                const uint32_t u = ps_.out_decls[i].usage;
                const uint32_t ui = ps_.out_decls[i].uindex;
                if (u == USAGE_POSITION && ui == 0u) {
                    ss << "    out.pos = o_" << i << ";\n";
                    pos_written = true;
                } else if (u == USAGE_PSIZE && ui == 0u) {
                    ss << "    out.psize = o_" << i << ".x;\n";
                } else {
                    uint32_t loc = 0;
                    if (semantic_to_user_loc(u, ui, &loc)) {
                        if (loc <= 1u) {
                            ss << "    out.attr_" << loc << " = half4(o_" << i << ");\n";
                        } else {
                            ss << "    out.attr_" << loc << " = o_" << i << ";\n";
                        }
                    }
                }
            }
            if (!pos_written && (ps_.output_mask & 1u)) {
                ss << "    out.pos = o_0;\n";
            }
        } else {
            ss << "    out.pos = o_pos;\n"
               << "    out.attr_0 = half4(o_d0);\n"
               << "    out.attr_1 = half4(o_d1);\n";
            for (uint32_t i = 0; i < 8u; ++i) {
                if (ps_.output_mask & (1u << i)) {
                    uint32_t loc = GTA4_MTL_LOC_TEXCOORD_BASE + i;
                    ss << "    out.attr_" << loc << " = o_" << i << ";\n";
                }
            }
        }
        ss << "    out.pos.xy += float2(vsSys.inv_vp.x, -vsSys.inv_vp.y) * out.pos.w;\n"
           << "    return out;\n"
           << "}\n";
        return true;
    }

    bool emit_pixel_shader(std::ostringstream &ss, const std::string &entry_name, std::string &err) {
        // PsIn (filtered by ps_allowed_loc_mask_)
        std::ostringstream psin_fields;
        bool has_psin_fields = false;
        if (ps_.uses_vpos) {
            psin_fields << "    float4 pos [[position]];\n";
            has_psin_fields = true;
        }
        if (ps_.uses_vface) {
            psin_fields << "    bool front_facing [[front_facing]];\n";
            has_psin_fields = true;
        }
        if (ps_.major >= 3u) {
            for (uint32_t i = 0; i < 16u; ++i) {
                if (!ps_.in_decls[i].declared) continue;
                uint32_t loc = 0;
                if (semantic_to_user_loc(ps_.in_decls[i].usage, ps_.in_decls[i].uindex, &loc)) {
                    if (((ps_allowed_loc_mask_ >> loc) & 1u) == 0u) continue;
                    const char *ty = (loc <= 1u) ? "half4" : "float4";
                    psin_fields << "    " << ty << " v_" << i << " [[user(loc" << loc << ")";
                    if (ps_.in_decls[i].centroid) psin_fields << ", centroid_perspective";
                    psin_fields << "]];\n";
                    has_psin_fields = true;
                }
            }
        } else {
            for (uint32_t i = 0; i < 2u; ++i) {
                if ((ps_.input_mask & (1u << i)) && ((ps_allowed_loc_mask_ >> i) & 1u) != 0u) {
                    psin_fields << "    half4 v_" << i << " [[user(loc" << i << ")]];\n";
                    has_psin_fields = true;
                }
            }
            for (uint32_t i = 0; i < 8u; ++i) {
                uint32_t loc = GTA4_MTL_LOC_TEXCOORD_BASE + i;
                if (ps_.in_decls[i].declared && ((ps_allowed_loc_mask_ >> loc) & 1u) != 0u) {
                    psin_fields << "    float4 t_" << i << " [[user(loc" << loc << ")]];\n";
                    has_psin_fields = true;
                }
            }
        }
        if (has_psin_fields) {
            ss << "struct PsIn {\n" << psin_fields.str() << "};\n\n";
        }

        // PsOut
        const bool emit_depth = ps_.writes_depth && !disable_depth_out_;
        const bool has_psout = ((ps_.output_mask & 0xFu) != 0u) || emit_depth;
        if (has_psout) {
            ss << "struct PsOut {\n";
            for (uint32_t i = 0; i < 4u; ++i) {
                if (ps_.output_mask & (1u << i)) {
                    const bool rt_fp32 = ((ps_fp32_rt_mask_ >> i) & 1u) != 0u;
                    ss << "    " << (rt_fp32 ? "float4" : "half4")
                       << " color" << i << " [[color(" << i << ")]];\n";
                }
            }
            if (emit_depth) {
                ss << "    float depth [[depth(any)]];\n";
            }
            ss << "};\n\n";
        }

        // Signature
        ss << "fragment " << (has_psout ? "PsOut" : "void") << " " << entry_name << "(\n";
        if (has_psin_fields) {
            ss << "    PsIn in [[stage_in]],\n";
        }
        ss << "    constant PsSysUniforms &psSys [[buffer(" << GTA4_MTL_BUF_SYS_UNIFORMS << ")]],\n"
           << "    constant float4 *c_buf [[buffer(" << GTA4_MTL_BUF_CONST_FLOAT << ")]]";
        if (ps_.sampler_mask != 0u) {
            ss << ",\n";
            emit_sampler_params(ss, false);
        }
        ss << "\n) {\n";

        if (ps_.uses_temp) {
            const uint32_t n_temps = (num_temps_ > 0u) ? num_temps_ : (ps_.max_temp + 1u);
            if (!ps_use_fp16_ || any_r_temp_) {
                ss << "    float4 r[" << n_temps << "] = {float4(0.0f)};\n";
            }
            if (ps_use_fp16_ && any_hr_temp_) {
                ss << "    half4 hr[" << n_temps << "] = {half4(0.0h)};\n";
            }
        }
        if (ps_.uses_aL) {
            ss << "    int aL = 0;\n";
        }
        for (uint32_t i = 0; i < 4u; ++i) {
            if (ps_.output_mask & (1u << i)) {
                const bool rt_fp32 = ((ps_fp32_rt_mask_ >> i) & 1u) != 0u;
                ss << "    " << (rt_fp32 ? "float4" : "half4")
                   << " oC_" << i << " = " << (rt_fp32 ? "float4(0.0f)" : "half4(0.0h)") << ";\n";
            }
        }
        if (ps_.writes_depth) {
            ss << "    float4 oDepth = float4(0.0f);\n";
        }

        if (!emit_body(ss, err)) return false;

        // Alpha test on oC0 when oC0 is written (strictly float comparison)
        if (ps_.output_mask & 1u) {
            ss << "    if (kAlphaFunc != 0u) {\n"
               << "        bool _apass = true;\n"
               << "        float _a = float(oC_0.a);\n"
               << "        float _ref = psSys.alpha_ref;\n"
               << "        switch (kAlphaFunc) {\n"
               << "            case 1u: _apass = false; break;\n"
               << "            case 2u: _apass = (_a < _ref); break;\n"
               << "            case 3u: _apass = (_a == _ref); break;\n"
               << "            case 4u: _apass = (_a <= _ref); break;\n"
               << "            case 5u: _apass = (_a > _ref); break;\n"
               << "            case 6u: _apass = (_a != _ref); break;\n"
               << "            case 7u: _apass = (_a >= _ref); break;\n"
               << "            default: _apass = true; break;\n"
               << "        }\n"
               << "        if (!_apass) discard_fragment();\n"
               << "    }\n";
        }

        if (has_psout) {
            ss << "    PsOut out = {};\n";
            for (uint32_t i = 0; i < 4u; ++i) {
                if (ps_.output_mask & (1u << i)) {
                    ss << "    out.color" << i << " = oC_" << i << ";\n";
                }
            }
            if (emit_depth) {
                ss << "    out.depth = oDepth.x;\n";
            }
            ss << "    return out;\n";
        }
        ss << "}\n";
        return true;
    }

    static const char *cmp_op_str(uint32_t spec) {
        switch (spec & 0x7u) {
            case 1u: return ">";
            case 2u: return "==";
            case 3u: return ">=";
            case 4u: return "<";
            case 5u: return "!=";
            case 6u: return "<=";
            default: return "==";
        }
    }

    void emit_tex_sample(std::ostringstream &ss, size_t insn_idx, const Instruction &insn) {
        const Operand &dst = insn.ops[0];
        const Operand &coord = insn.ops[1];
        const Operand &samp = insn.ops[2];
        const uint32_t s_idx = samp.rnum & 0xFu;
        const uint32_t stype = ps_.samplers[s_idx].stype;

        const std::string cvar = next_tmp("_coord");
        const std::string tvar = next_tmp("_tex");
        ss << indent_str() << "float4 " << cvar << " = "
           << emit_src_ctx(insn_idx, coord, 0xFu, false) << ";\n";

        std::string sample_call;
        if (stype == SAMP_CUBE) {
            if (insn.op == OP_TEXLDL) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + cvar + ".xyz, level(" + cvar + ".w))";
            } else if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + cvar + ".xyz, gradientcube((" +
                              emit_src_ctx(insn_idx, insn.ops[3], 0xFu, false) + ").xyz, (" +
                              emit_src_ctx(insn_idx, insn.ops[4], 0xFu, false) + ").xyz))";
            } else if (insn.op == OP_TEXLD && (insn.spec & 0x3u) == 2u) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + cvar + ".xyz, bias(" + cvar + ".w))";
            } else if (!ps_.is_ps) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + cvar + ".xyz, level(0.0f))";
            } else {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + cvar + ".xyz)";
            }
            ss << indent_str() << "float4 " << tvar << " = " << sample_call << ";\n";
        } else if (stype == SAMP_VOLUME) {
            if (insn.op == OP_TEXLDL) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + cvar + ".xyz, level(" + cvar + ".w))";
            } else if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + cvar + ".xyz, gradient3d((" +
                              emit_src_ctx(insn_idx, insn.ops[3], 0xFu, false) + ").xyz, (" +
                              emit_src_ctx(insn_idx, insn.ops[4], 0xFu, false) + ").xyz))";
            } else if (insn.op == OP_TEXLD && (insn.spec & 0x3u) == 2u) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + cvar + ".xyz, bias(" + cvar + ".w))";
            } else if (!ps_.is_ps) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + cvar + ".xyz, level(0.0f))";
            } else {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + cvar + ".xyz)";
            }
            ss << indent_str() << "float4 " << tvar << " = " << sample_call << ";\n";
        } else {
            // 2D sampler
            std::string uv_expr = cvar + ".xy";
            std::string ref_expr = cvar + ".z";
            if (ps_.is_ps) {
                if (insn.op == OP_TEXLD && (insn.spec & 0x3u) == 1u) {
                    // Projective texldp
                    uv_expr = "(" + cvar + ".xy / " + cvar + ".w)";
                    ref_expr = "(" + cvar + ".z / " + cvar + ".w)";
                } else {
                    const std::string pflag = "(((psSys.sampler_proj_mask >> " +
                                              std::to_string(s_idx) + "u) & 1u) != 0u)";
                    const std::string invw = next_tmp("_invw");
                    ss << indent_str() << "float " << invw << " = " << pflag << " ? (1.0f / "
                       << cvar << ".w) : 1.0f;\n";
                    uv_expr = "(" + cvar + ".xy * " + invw + ")";
                    ref_expr = "(" + cvar + ".z * " + invw + ")";
                }
            }

            if (insn.op == OP_TEXLDL) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + uv_expr + ", level(" + cvar + ".w))";
            } else if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + uv_expr + ", gradient2d((" +
                              emit_src_ctx(insn_idx, insn.ops[3], 0xFu, false) + ").xy, (" +
                              emit_src_ctx(insn_idx, insn.ops[4], 0xFu, false) + ").xy))";
            } else if (insn.op == OP_TEXLD && (insn.spec & 0x3u) == 2u) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + uv_expr + ", bias(" + cvar + ".w))";
            } else if (!ps_.is_ps) {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + uv_expr + ", level(0.0f))";
            } else {
                sample_call = "tex_s" + std::to_string(s_idx) + ".sample(samp_s" +
                              std::to_string(s_idx) + ", " + uv_expr + ")";
            }

            ss << indent_str() << "float4 " << tvar << " = " << sample_call << ";\n";
            if (ps_.is_ps) {
                // Dref comparison in ALU (never depth2d)
                ss << indent_str() << "if (((psSys.sampler_dref_mask >> " << s_idx
                   << "u) & 1u) != 0u) {\n"
                   << indent_str() << "    " << tvar << " = float4((" << ref_expr
                   << " <= " << tvar << ".r) ? 1.0f : 0.0f);\n"
                   << indent_str() << "}\n";
            }
        }

        const uint32_t sswiz = decode_swizzle(samp.token);
        std::string res = (sswiz == 0xE4u) ? tvar : ("(" + tvar + ")." + swizzle_str(sswiz));
        emit_dst_assign_ctx(ss, insn_idx, dst, res, false);
    }

    void emit_matrix_mul(std::ostringstream &ss, size_t insn_idx, const Instruction &insn, int rows, int cols) {
        const Operand &dst = insn.ops[0];
        const Operand &s0 = insn.ops[1];
        const Operand &s1 = insn.ops[2];

        const std::string v0 = next_tmp("_mv");
        ss << indent_str() << "float4 " << v0 << " = "
           << emit_src_ctx(insn_idx, s0, 0xFu, false) << ";\n";

        auto row_expr = [&](int r) -> std::string {
            std::string row_reg;
            if (s1.rtype == REG_CONST) {
                row_reg = emit_const_read_offset(s1.rnum, static_cast<uint32_t>(r), &s1);
            } else if (ps_.is_ps && ps_use_fp16_ && s1.rtype == REG_TEMP) {
                row_reg = emit_temp_src_vec4(insn_idx, s1.rnum + static_cast<uint32_t>(r),
                                             0xE4u, 0xFu, false);
            } else {
                row_reg = reg_base_expr(s1.rtype, s1.rnum + static_cast<uint32_t>(r), &s1);
            }
            const std::string comp = (cols == 4) ? "xyzw" : (cols == 3) ? "xyz" : "xy";
            return "dot(" + v0 + "." + comp + ", (" + row_reg + ")." + comp + ")";
        };

        std::string elems[4] = {"0.0f", "0.0f", "0.0f", "1.0f"};
        for (int r = 0; r < rows; ++r) {
            elems[r] = row_expr(r);
        }
        const std::string mres = next_tmp("_m");
        ss << indent_str() << "float4 " << mres << " = float4("
           << elems[0] << ", " << elems[1] << ", " << elems[2] << ", " << elems[3] << ");\n";
        emit_dst_assign_ctx(ss, insn_idx, dst, mres, false);
    }

    bool can_exec_fp16(size_t idx) const {
        if (!ps_.is_ps || !ps_use_fp16_) return false;
        const auto &insn = ps_.insns[idx];
        if (is_fp32_sink_def_[idx]) return false;
        if (is_inherent_fp32_math_op(insn.op)) return false;
        if (insn.ops.empty()) return false;
        const uint32_t dmod = decode_dst_mod(insn.ops[0].token);
        if (dmod & 0x2u) return true; // _pp
        for (size_t k = 1; k < insn.ops.size(); ++k) {
            if (insn.op == OP_SINCOS && k > 1u) break;
            const uint32_t lanes = operand_needed_lanes(insn, k);
            if (is_operand_fp32(idx, k, lanes)) return false;
        }
        return true;
    }

    bool emit_body(std::ostringstream &ss, std::string &err) {
        for (size_t i = 0; i < ps_.insns.size(); ++i) {
            const auto &insn = ps_.insns[i];
            const bool exec16 = can_exec_fp16(i);
            auto src_fn = [&](size_t k, bool fp16) -> std::string {
                return emit_src_ctx(i, insn.ops[k], operand_needed_lanes(insn, k), fp16);
            };

            switch (insn.op) {
                case OP_NOP:
                    break;

                case OP_MOV: {
                    if (insn.ops.size() < 2) { err = "MOV operands"; return false; }
                    if (insn.ops[0].rtype == REG_ADDR_TEX && !ps_.is_ps) {
                        const uint32_t wm = decode_wmask(insn.ops[0].token);
                        const std::string m = wmask_str(wm);
                        ss << indent_str() << "a0." << m << " = int4(rint("
                           << emit_src(insn.ops[1]) << "))." << m << ";\n";
                    } else {
                        emit_dst_assign_ctx(ss, i, insn.ops[0], src_fn(1, exec16), exec16);
                    }
                    break;
                }

                case OP_MOVA: {
                    if (insn.ops.size() < 2) { err = "MOVA operands"; return false; }
                    const uint32_t wm = decode_wmask(insn.ops[0].token);
                    const std::string m = wmask_str(wm);
                    ss << indent_str() << "a0." << m << " = int4(rint("
                       << emit_src(insn.ops[1]) << "))." << m << ";\n";
                    break;
                }

                case OP_ADD:
                    if (insn.ops.size() < 3) { err = "ADD operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "(" + src_fn(1, exec16) + " + " + src_fn(2, exec16) + ")", exec16);
                    break;

                case OP_SUB:
                    if (insn.ops.size() < 3) { err = "SUB operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "(" + src_fn(1, exec16) + " - " + src_fn(2, exec16) + ")", exec16);
                    break;

                case OP_MUL:
                    if (insn.ops.size() < 3) { err = "MUL operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "(" + src_fn(1, exec16) + " * " + src_fn(2, exec16) + ")", exec16);
                    break;

                case OP_MAD:
                    if (insn.ops.size() < 4) { err = "MAD operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "fma(" + src_fn(1, exec16) + ", " + src_fn(2, exec16) + ", " + src_fn(3, exec16) + ")",
                        exec16);
                    break;

                case OP_RCP:
                    if (insn.ops.size() < 2) { err = "RCP operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "float4(1.0f / (" + src_fn(1, false) + ").x)", false);
                    break;

                case OP_RSQ:
                    if (insn.ops.size() < 2) { err = "RSQ operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "float4(rsqrt(abs((" + src_fn(1, false) + ").x)))", false);
                    break;

                case OP_DP3:
                    if (insn.ops.size() < 3) { err = "DP3 operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        std::string(exec16 ? "half4" : "float4") +
                        "(dot((" + src_fn(1, exec16) + ").xyz, (" + src_fn(2, exec16) + ").xyz))",
                        exec16);
                    break;

                case OP_DP4:
                    if (insn.ops.size() < 3) { err = "DP4 operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        std::string(exec16 ? "half4" : "float4") +
                        "(dot(" + src_fn(1, exec16) + ", " + src_fn(2, exec16) + "))",
                        exec16);
                    break;

                case OP_DP2ADD:
                    if (insn.ops.size() < 4) { err = "DP2ADD operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        std::string(exec16 ? "half4" : "float4") +
                        "(dot((" + src_fn(1, exec16) + ").xy, (" + src_fn(2, exec16) + ").xy) + (" +
                        src_fn(3, exec16) + ").x)",
                        exec16);
                    break;

                case OP_MIN:
                    if (insn.ops.size() < 3) { err = "MIN operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "min(" + src_fn(1, exec16) + ", " + src_fn(2, exec16) + ")", exec16);
                    break;

                case OP_MAX:
                    if (insn.ops.size() < 3) { err = "MAX operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "max(" + src_fn(1, exec16) + ", " + src_fn(2, exec16) + ")", exec16);
                    break;

                case OP_SLT: {
                    if (insn.ops.size() < 3) { err = "SLT operands"; return false; }
                    const bool res16 = ps_.is_ps && ps_use_fp16_ && !is_fp32_out_[i];
                    const bool cmp16 = exec16;
                    const char *z = res16 ? "half4(0.0h)" : "float4(0.0f)";
                    const char *o = res16 ? "half4(1.0h)" : "float4(1.0f)";
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        std::string("select(") + z + ", " + o + ", (" + src_fn(1, cmp16) +
                        ") < (" + src_fn(2, cmp16) + "))",
                        res16);
                    break;
                }

                case OP_SGE: {
                    if (insn.ops.size() < 3) { err = "SGE operands"; return false; }
                    const bool res16 = ps_.is_ps && ps_use_fp16_ && !is_fp32_out_[i];
                    const bool cmp16 = exec16;
                    const char *z = res16 ? "half4(0.0h)" : "float4(0.0f)";
                    const char *o = res16 ? "half4(1.0h)" : "float4(1.0f)";
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        std::string("select(") + z + ", " + o + ", (" + src_fn(1, cmp16) +
                        ") >= (" + src_fn(2, cmp16) + "))",
                        res16);
                    break;
                }

                case OP_CMP: {
                    if (insn.ops.size() < 4) { err = "CMP operands"; return false; }
                    const bool has_pp = (decode_dst_mod(insn.ops[0].token) & 0x2u) != 0u;
                    const bool cmp16 = ps_.is_ps && ps_use_fp16_ && !is_fp32_sink_read_[i][1] &&
                                       (has_pp || !is_operand_fp32(i, 1, operand_needed_lanes(insn, 1)));
                    const bool val16 = ps_.is_ps && ps_use_fp16_ && !is_fp32_sink_def_[i] &&
                                       (has_pp || (!is_operand_fp32(i, 2, operand_needed_lanes(insn, 2)) &&
                                                   !is_operand_fp32(i, 3, operand_needed_lanes(insn, 3))));
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "select(" + src_fn(3, val16) + ", " + src_fn(2, val16) + ", (" +
                        src_fn(1, cmp16) + ") >= " + (cmp16 ? "0.0h" : "0.0f") + ")",
                        val16);
                    break;
                }

                case OP_EXP:
                    if (insn.ops.size() < 2) { err = "EXP operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "float4(exp2((" + src_fn(1, false) + ").x))", false);
                    break;

                case OP_LOG:
                    if (insn.ops.size() < 2) { err = "LOG operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "float4(log2(abs((" + src_fn(1, false) + ").x)))", false);
                    break;

                case OP_POW: {
                    if (insn.ops.size() < 3) { err = "POW operands"; return false; }
                    const std::string p0 = next_tmp("_pw0");
                    const std::string p1 = next_tmp("_pw1");
                    ss << indent_str() << "float " << p0 << " = (" << src_fn(1, false) << ").x;\n"
                       << indent_str() << "float " << p1 << " = (" << src_fn(2, false) << ").x;\n";
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "float4((" + p0 + " == 0.0f && " + p1 + " == 0.0f) ? 1.0f : pow(abs(" + p0 + "), " + p1 + "))",
                        false);
                    break;
                }

                case OP_LRP:
                    if (insn.ops.size() < 4) { err = "LRP operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "mix(" + src_fn(3, exec16) + ", " + src_fn(2, exec16) + ", " + src_fn(1, exec16) + ")",
                        exec16);
                    break;

                case OP_FRC:
                    if (insn.ops.size() < 2) { err = "FRC operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "fract(" + src_fn(1, exec16) + ")", exec16);
                    break;

                case OP_ABS:
                    if (insn.ops.size() < 2) { err = "ABS operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "abs(" + src_fn(1, exec16) + ")", exec16);
                    break;

                case OP_NRM:
                    if (insn.ops.size() < 2) { err = "NRM operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "d3d9_nrm(" + src_fn(1, false) + ")", false);
                    break;

                case OP_LIT:
                    if (insn.ops.size() < 2) { err = "LIT operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "d3d9_lit(" + src_fn(1, false) + ")", false);
                    break;

                case OP_DST:
                    if (insn.ops.size() < 3) { err = "DST operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        std::string(exec16 ? "half4(1.0h, (" : "float4(1.0f, (") +
                        src_fn(1, exec16) + ").y * (" + src_fn(2, exec16) + ").y, (" +
                        src_fn(1, exec16) + ").z, (" + src_fn(2, exec16) + ").w)",
                        exec16);
                    break;

                case OP_CRS: {
                    if (insn.ops.size() < 3) { err = "CRS operands"; return false; }
                    const std::string c = next_tmp("_crs");
                    ss << indent_str() << (exec16 ? "half4 " : "float4 ") << c << " = "
                       << (exec16 ? "half4" : "float4") << "(cross((" << src_fn(1, exec16)
                       << ").xyz, (" << src_fn(2, exec16) << ").xyz), "
                       << (exec16 ? "0.0h" : "0.0f") << ");\n";
                    emit_dst_assign_ctx(ss, i, insn.ops[0], c, exec16);
                    break;
                }

                case OP_SGN:
                    if (insn.ops.size() < 2) { err = "SGN operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "sign(" + src_fn(1, exec16) + ")", exec16);
                    break;

                case OP_SINCOS: {
                    if (insn.ops.size() < 2) { err = "SINCOS operands"; return false; }
                    const std::string ang = next_tmp("_ang");
                    const std::string scv = next_tmp("_sc");
                    ss << indent_str() << "float " << ang << " = (" << src_fn(1, false) << ").x;\n"
                       << indent_str() << "float4 " << scv << " = float4(cos(" << ang << "), sin(" << ang << "), 0.0f, 1.0f);\n";
                    emit_dst_assign_ctx(ss, i, insn.ops[0], scv, false);
                    break;
                }

                case OP_M4x4: emit_matrix_mul(ss, i, insn, 4, 4); break;
                case OP_M4x3: emit_matrix_mul(ss, i, insn, 3, 4); break;
                case OP_M3x4: emit_matrix_mul(ss, i, insn, 4, 3); break;
                case OP_M3x3: emit_matrix_mul(ss, i, insn, 3, 3); break;
                case OP_M3x2: emit_matrix_mul(ss, i, insn, 2, 3); break;

                case OP_DSX:
                    if (insn.ops.size() < 2) { err = "DSX operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "dfdx(" + src_fn(1, false) + ")", false);
                    break;

                case OP_DSY:
                    if (insn.ops.size() < 2) { err = "DSY operands"; return false; }
                    emit_dst_assign_ctx(ss, i, insn.ops[0],
                        "dfdy(" + src_fn(1, false) + ")", false);
                    break;

                case OP_TEXLD:
                case OP_TEXLDL:
                case OP_TEXLDD:
                    if (insn.ops.size() < 3) { err = "TEX operands"; return false; }
                    emit_tex_sample(ss, i, insn);
                    break;

                case OP_TEXKILL: {
                    if (insn.ops.empty()) { err = "TEXKILL operands"; return false; }
                    const Operand &opr = insn.ops[0];
                    const uint32_t wm = decode_wmask(opr.token);
                    std::string expr;
                    if (ps_.is_ps && ps_use_fp16_ && opr.rtype == REG_TEMP) {
                        uint32_t lanes = (wm == 0xFu || wm == 0x7u) ? 0x7u : (wm != 0u ? wm : 0x7u);
                        expr = emit_temp_src_vec4(i, opr.rnum, 0xE4u, lanes, false);
                    } else if (ps_.is_ps && opr.rtype == REG_INPUT) {
                        if (!is_ps_reg_allowed(REG_INPUT, opr.rnum)) {
                            expr = "float4(0.0f, 0.0f, 0.0f, 1.0f)";
                        } else if (is_ps_input_fp16(opr.rnum)) {
                            expr = "float4(in.v_" + std::to_string(opr.rnum) + ")";
                        } else {
                            expr = "in.v_" + std::to_string(opr.rnum);
                        }
                    } else {
                        expr = reg_base_expr(opr.rtype, opr.rnum);
                    }
                    if (wm == 0xFu || wm == 0x7u) {
                        ss << indent_str() << "if (any((" << expr << ").xyz < 0.0f)) discard_fragment();\n";
                    } else {
                        const std::string m = wmask_str(wm);
                        if (m.size() == 1) {
                            ss << indent_str() << "if ((" << expr << ")." << m << " < 0.0f) discard_fragment();\n";
                        } else if (!m.empty()) {
                            ss << indent_str() << "if (any((" << expr << ")." << m << " < 0.0f)) discard_fragment();\n";
                        }
                    }
                    break;
                }

                case OP_IF:
                    if (insn.ops.empty()) { err = "IF operands"; return false; }
                    ss << indent_str() << "if (" << emit_bool_const(insn.ops[0].rnum) << ") {\n";
                    ++indent_;
                    break;

                case OP_IFC:
                    if (insn.ops.size() < 2) { err = "IFC operands"; return false; }
                    ss << indent_str() << "if ((" << src_fn(0, false) << ").x "
                       << cmp_op_str(insn.spec) << " (" << src_fn(1, false) << ").x) {\n";
                    ++indent_;
                    break;

                case OP_ELSE:
                    if (indent_ > 1) --indent_;
                    ss << indent_str() << "} else {\n";
                    ++indent_;
                    break;

                case OP_ENDIF:
                    if (indent_ > 1) --indent_;
                    ss << indent_str() << "}\n";
                    break;

                case OP_REP: {
                    if (insn.ops.empty()) { err = "REP operands"; return false; }
                    const int lid = loop_id_++;
                    const std::string ic = emit_int_const(insn.ops[0].rnum);
                    ss << indent_str() << "for (int _rep" << lid << " = 0, _rep_n" << lid
                       << " = (" << ic << ").x; _rep" << lid << " < _rep_n" << lid
                       << "; ++_rep" << lid << ") {\n";
                    ++indent_;
                    break;
                }

                case OP_ENDREP:
                    if (indent_ > 1) --indent_;
                    ss << indent_str() << "}\n";
                    break;

                case OP_LOOP: {
                    if (insn.ops.size() < 2) { err = "LOOP operands"; return false; }
                    const int lid = loop_id_++;
                    const std::string ic = emit_int_const(insn.ops[1].rnum);
                    ss << indent_str() << "{\n";
                    ++indent_;
                    ss << indent_str() << "int4 _lp" << lid << " = " << ic << ";\n"
                       << indent_str() << "aL = _lp" << lid << ".y;\n"
                       << indent_str() << "for (int _li" << lid << " = 0; _li" << lid
                       << " < _lp" << lid << ".x; ++_li" << lid << ", aL += _lp" << lid << ".z) {\n";
                    ++indent_;
                    break;
                }

                case OP_ENDLOOP:
                    if (indent_ > 1) --indent_;
                    ss << indent_str() << "}\n";
                    if (indent_ > 1) --indent_;
                    ss << indent_str() << "}\n";
                    break;

                case OP_BREAK:
                    ss << indent_str() << "break;\n";
                    break;

                case OP_BREAKC:
                    if (insn.ops.size() < 2) { err = "BREAKC operands"; return false; }
                    ss << indent_str() << "if ((" << src_fn(0, false) << ").x "
                       << cmp_op_str(insn.spec) << " (" << src_fn(1, false) << ").x) break;\n";
                    break;

                default: {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "unsupported SM3.0 opcode 0x%02X", insn.op);
                    err = buf;
                    return false;
                }
            }
        }
        return true;
    }
};

static const char kBuiltinHelperMsl[] = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VsSysUniforms {
    float2 inv_vp;
    float2 _pad0;
    uint bool_mask;
    uint dec3n_attr_mask;
    uint2 _pad1;
    int4 vs_i[16];
};

struct RhwIn {
    float4 pos    [[attribute(0)]];
    float4 color0 [[attribute(1)]];
    float4 color1 [[attribute(2)]];
    float4 tex0   [[attribute(3)]];
    float4 tex1   [[attribute(4)]];
    float4 tex2   [[attribute(5)]];
    float4 tex3   [[attribute(6)]];
};

struct RhwOut {
    float4 pos    [[position]];
    half4  color0 [[user(loc0)]];
    half4  color1 [[user(loc1)]];
    float4 tex0   [[user(loc2)]];
    float4 tex1   [[user(loc3)]];
    float4 tex2   [[user(loc4)]];
    float4 tex3   [[user(loc5)]];
};

vertex RhwOut vs_passthru_rhw(
    RhwIn in [[stage_in]],
    constant VsSysUniforms &vsSys [[buffer(29)]]
) {
    RhwOut out;
    float ndc_x = (in.pos.x + 0.5f) * 2.0f * vsSys.inv_vp.x - 1.0f;
    float ndc_y = 1.0f - (in.pos.y + 0.5f) * 2.0f * vsSys.inv_vp.y;
    float w = (abs(in.pos.w) > 1e-6f) ? (1.0f / in.pos.w) : 1.0f;
    out.pos = float4(ndc_x * w, ndc_y * w, in.pos.z * w, w);
    out.color0 = half4(in.color0);
    out.color1 = half4(in.color1);
    out.tex0 = in.tex0;
    out.tex1 = in.tex1;
    out.tex2 = in.tex2;
    out.tex3 = in.tex3;
    return out;
}

struct FullscreenQuadOut {
    float4 pos  [[position]];
    float4 tex0 [[user(loc2)]];
};

vertex FullscreenQuadOut vs_fullscreen_quad(uint vid [[vertex_id]]) {
    FullscreenQuadOut out;
    float2 uv = float2((vid << 1) & 2u, vid & 2u);
    out.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    out.tex0 = float4(uv, 0.0f, 1.0f);
    return out;
}

vertex FullscreenQuadOut vs_stretch_rect(
    uint vid [[vertex_id]],
    constant float4 &uv_rect [[buffer(30)]]
) {
    FullscreenQuadOut out;
    float2 q = float2((vid << 1) & 2u, vid & 2u);
    out.pos = float4(q.x * 2.0f - 1.0f, 1.0f - q.y * 2.0f, 0.0f, 1.0f);
    out.tex0 = float4(uv_rect.xy + q * uv_rect.zw, 0.0f, 1.0f);
    return out;
}

struct BlitIn {
    float4 tex0 [[user(loc2)]];
};

fragment float4 fs_blit_copy(
    BlitIn in [[stage_in]],
    texture2d<float> srcTex [[texture(0)]],
    sampler srcSamp [[sampler(0)]]
) {
    return srcTex.sample(srcSamp, in.tex0.xy);
}

static inline float lanczos2_weight(float d2) {
    // Fast rational approximation of Lanczos2 (from FSR1 EASU) for d^2 in [0, 4]
    float x = min(d2, 4.0f);
    float w_b = (2.0f / 5.0f) * x - 1.0f;
    float w_a = (1.0f / 4.0f) * x - 1.0f;
    float w = ((25.0f / 16.0f) * w_b * w_b - (9.0f / 16.0f)) * (w_a * w_a);
    return w;
}

static inline float rcas_luma(float3 c) {
    return c.g * 0.5f + (c.r * 0.25f + c.b * 0.25f);
}

fragment float4 fs_easu_rcas(
    BlitIn in [[stage_in]],
    texture2d<float> srcTex [[texture(0)]],
    sampler srcSamp [[sampler(0)]]
) {
    int2 dim = int2(srcTex.get_width(), srcTex.get_height());
    float2 fdim = float2(dim);
    float2 p = in.tex0.xy * fdim - 0.5f;
    int2 ip = int2(floor(p));
    float2 f = p - float2(ip);

    auto fetch = [&](int dx, int dy) -> float4 {
        int2 c = clamp(ip + int2(dx, dy), int2(0), dim - 1);
        return srcTex.read(uint2(c));
    };

    // 12-tap Lanczos2 footprint (4x4 minus the 4 outer corners)
    float4 c00 = fetch(0, 0);
    float4 c10 = fetch(1, 0);
    float4 c01 = fetch(0, 1);
    float4 c11 = fetch(1, 1);

    float4 min4 = min(min(c00, c10), min(c01, c11));
    float4 max4 = max(max(c00, c10), max(c01, c11));

    const int2 offsets[12] = {
        int2( 0, -1), int2( 1, -1),
        int2(-1,  0), int2( 0,  0), int2( 1,  0), int2( 2,  0),
        int2(-1,  1), int2( 0,  1), int2( 1,  1), int2( 2,  1),
        int2( 0,  2), int2( 1,  2)
    };

    float3 accum = float3(0.0f);
    float wsum = 0.0f;
    for (int i = 0; i < 12; ++i) {
        int2 o = offsets[i];
        float4 tap = (o.x >= 0 && o.x <= 1 && o.y >= 0 && o.y <= 1)
            ? ((o.y == 0) ? ((o.x == 0) ? c00 : c10) : ((o.x == 0) ? c01 : c11))
            : fetch(o.x, o.y);
        float2 d = float2(o) - f;
        float w = lanczos2_weight(dot(d, d));
        accum += tap.rgb * w;
        wsum += w;
    }

    float3 up = (abs(wsum) > 1e-5f) ? (accum / wsum) : c00.rgb;
    up = clamp(up, min4.rgb, max4.rgb);

    // Light RCAS contrast-adaptive sharpening around nearest texel cross
    int2 ic = clamp(int2(round(p)), int2(0), dim - 1);
    float3 n = srcTex.read(uint2(clamp(ic + int2( 0, -1), int2(0), dim - 1))).rgb;
    float3 w = srcTex.read(uint2(clamp(ic + int2(-1,  0), int2(0), dim - 1))).rgb;
    float3 e = srcTex.read(uint2(clamp(ic + int2( 1,  0), int2(0), dim - 1))).rgb;
    float3 s = srcTex.read(uint2(clamp(ic + int2( 0,  1), int2(0), dim - 1))).rgb;

    float ln = rcas_luma(n);
    float lw = rcas_luma(w);
    float le = rcas_luma(e);
    float ls = rcas_luma(s);
    float lc = rcas_luma(up);

    float mn = min(min(ln, lw), min(le, min(ls, lc)));
    float mx = max(max(ln, lw), max(le, max(ls, lc)));
    float hit_min = mn / max(4.0f * mx, 1e-5f);
    float hit_max = (1.0f - mx) / max(4.0f * mn - 4.0f, -1e-5f);
    float lobe = max(-0.18f, -max(hit_min, hit_max) * 0.25f);
    float3 sharp = (up + (n + w + e + s) * lobe) / max(1.0f + 4.0f * lobe, 1e-5f);
    sharp = clamp(sharp, min(min(n, w), min(e, min(s, up))), max(max(n, w), max(e, max(s, up))));

    float alpha = srcTex.sample(srcSamp, in.tex0.xy).a;
    return float4(sharp, alpha);
}
)MSL";

} // namespace

// ============================================================================
// Public C API
// ============================================================================
extern "C" {

uint64_t gta4_mtl_hash_bytecode(const uint32_t *bytecode,
                                uint32_t max_dwords,
                                uint32_t *out_dwords) {
    if (!bytecode || max_dwords == 0u) {
        if (out_dwords) *out_dwords = 0u;
        return 0u;
    }

    const uint32_t ver = bytecode[0];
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
            if (i + 1u + clen > max_dwords) {
                i = max_dwords;
                break;
            }
            i += 1u + clen;
            continue;
        }
        if (op == OP_PHASE) {
            ++i;
            continue;
        }
        uint32_t size = (tok >> 24) & 0xFu;
        if (major == 2u && size == 0u) {
            size = fallback_sm2_op_dwords(op);
        }
        if (i + 1u + size > max_dwords) {
            i = max_dwords;
            break;
        }
        i += 1u + size;
    }

    if (out_dwords) *out_dwords = i;

    uint64_t h = 0xCBF29CE484222325ULL ^ static_cast<uint64_t>(i);
    for (uint32_t k = 0; k < i; ++k) {
        h ^= static_cast<uint64_t>(bytecode[k]);
        h = splitmix64(h);
    }
    return h;
}

int gta4_mtl_translate_sm3_ex2(const uint32_t *bytecode,
                               uint32_t max_dwords,
                               int is_ps,
                               uint32_t vs_decl_dec3n_mask,
                               uint32_t ps_allowed_loc_mask,
                               int disable_depth_out,
                               uint32_t ps_fp32_rt_mask,
                               gta4_mtl_shader_info_t *out_info,
                               char *err_buf,
                               size_t err_cap) {
    if (!out_info) {
        set_err(err_buf, err_cap, "out_info is null");
        return -1;
    }
    std::memset(out_info, 0, sizeof(*out_info));

    ParsedShader ps;
    std::string err;
    if (!parse_bytecode(bytecode, max_dwords, is_ps, ps, err)) {
        set_err(err_buf, err_cap, err);
        return -1;
    }

    uint32_t dwords = 0;
    ps.hash64 = gta4_mtl_hash_bytecode(bytecode, ps.dword_len, &dwords);

    std::string msl;
    std::string entry;
    MslEmitter emitter(ps,
                       vs_decl_dec3n_mask,
                       ps_allowed_loc_mask,
                       disable_depth_out != 0,
                       ps_fp32_rt_mask);
    if (!emitter.emit(msl, entry, err)) {
        set_err(err_buf, err_cap, err);
        return -1;
    }

    char *heap_msl = static_cast<char *>(std::malloc(msl.size() + 1u));
    if (!heap_msl) {
        set_err(err_buf, err_cap, "out of memory allocating msl_source");
        return -1;
    }
    std::memcpy(heap_msl, msl.data(), msl.size() + 1u);

    out_info->bytecode_hash64 = ps.hash64;
    out_info->input_mask = ps.input_mask;
    out_info->output_mask = ps.output_mask;
    out_info->sampler_mask = ps.sampler_mask;
    out_info->cube_sampler_mask = ps.cube_sampler_mask;
    out_info->vol_sampler_mask = ps.vol_sampler_mask;
    out_info->max_const_reg = ps.max_const_reg;
    out_info->vs_out_loc_mask = ps.vs_out_loc_mask;
    out_info->ps_in_loc_mask = ps.ps_in_loc_mask;
    out_info->is_ps = ps.is_ps ? 1 : 0;
    out_info->writes_depth = (ps.writes_depth && disable_depth_out == 0) ? 1 : 0;
    out_info->uses_vpos = ps.uses_vpos ? 1 : 0;
    std::snprintf(out_info->entry_name, sizeof(out_info->entry_name), "%s", entry.c_str());
    out_info->msl_source = heap_msl;
    return 0;
}

int gta4_mtl_translate_sm3_ex(const uint32_t *bytecode,
                              uint32_t max_dwords,
                              int is_ps,
                              uint32_t vs_decl_dec3n_mask,
                              uint32_t ps_allowed_loc_mask,
                              int disable_depth_out,
                              gta4_mtl_shader_info_t *out_info,
                              char *err_buf,
                              size_t err_cap) {
    return gta4_mtl_translate_sm3_ex2(bytecode,
                                      max_dwords,
                                      is_ps,
                                      vs_decl_dec3n_mask,
                                      ps_allowed_loc_mask,
                                      disable_depth_out,
                                      0u,
                                      out_info,
                                      err_buf,
                                      err_cap);
}

int gta4_mtl_translate_sm3(const uint32_t *bytecode,
                           uint32_t max_dwords,
                           int is_ps,
                           uint32_t vs_decl_dec3n_mask,
                           gta4_mtl_shader_info_t *out_info,
                           char *err_buf,
                           size_t err_cap) {
    return gta4_mtl_translate_sm3_ex2(bytecode,
                                      max_dwords,
                                      is_ps,
                                      vs_decl_dec3n_mask,
                                      0xFFFFFFFFu,
                                      0,
                                      0u,
                                      out_info,
                                      err_buf,
                                      err_cap);
}

void gta4_mtl_free_shader_info(gta4_mtl_shader_info_t *info) {
    if (!info) return;
    if (info->msl_source) {
        std::free(info->msl_source);
        info->msl_source = nullptr;
    }
}

const char *gta4_mtl_get_builtin_helper_msl(void) {
    return kBuiltinHelperMsl;
}

} // extern "C"
