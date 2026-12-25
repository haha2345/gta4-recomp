/*
 * runtime/d3d9_bridge/sm3_ir.h
 *
 * Shared Direct3D 9 Shader Model 2.0 / 3.0 bytecode parser, IR structs,
 * bytecode hasher, and DualBank SSA FP16 taint analyzer used by both
 * Metal (MSL) and native Android Vulkan (SPIR-V) shader backends.
 */
#ifndef GTA4_SM3_IR_H
#define GTA4_SM3_IR_H

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace gta4::sm3 {

static constexpr uint32_t kMaxConstRegs     = 256u;
static constexpr uint32_t kMaxPsConstRegs   = 224u;
static constexpr uint32_t kLocColorBase     = 0u;   /* COLOR0..1 -> loc0..loc1 */
static constexpr uint32_t kLocTexcoordBase  = 2u;   /* TEXCOORD0..15 -> loc2..loc17 */
static constexpr uint32_t kLocFog           = 18u;  /* FOG0 -> loc18 */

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
    REG_OUTPUT    = 6,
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
    SMOD_NONE    = 0,
    SMOD_NEG     = 1,
    SMOD_BIAS    = 2,
    SMOD_BIASNEG = 3,
    SMOD_SIGN    = 4,
    SMOD_SIGNNEG = 5,
    SMOD_COMP    = 6,
    SMOD_X2      = 7,
    SMOD_X2NEG   = 8,
    SMOD_DZ      = 9,
    SMOD_DW      = 10,
    SMOD_ABS     = 11,
    SMOD_ABSNEG  = 12,
    SMOD_NOT     = 13
};

enum BankKind : uint8_t {
    BANK_FP32 = 0,
    BANK_FP16 = 1
};

static inline uint32_t decode_reg_type(uint32_t tok) {
    return ((tok >> 28) & 0x7u) | (((tok >> 11) & 0x3u) << 3);
}
static inline uint32_t decode_reg_num(uint32_t tok)   { return tok & 0x7FFu; }
static inline bool     decode_rel_addr(uint32_t tok)  { return ((tok >> 13) & 0x1u) != 0u; }
static inline uint32_t decode_wmask(uint32_t tok)     { return (tok >> 16) & 0xFu; }
static inline uint32_t decode_dst_mod(uint32_t tok)   { return (tok >> 20) & 0xFu; }
static inline uint32_t decode_dst_shift(uint32_t tok) { return (tok >> 24) & 0xFu; }
static inline uint32_t decode_swizzle(uint32_t tok)   { return (tok >> 16) & 0xFFu; }
static inline uint32_t decode_src_mod(uint32_t tok)   { return (tok >> 24) & 0xFu; }

static inline bool semantic_to_user_loc(uint32_t usage, uint32_t uindex, uint32_t *out_loc) {
    if (usage == USAGE_COLOR && uindex < 2u) {
        *out_loc = kLocColorBase + uindex;
        return true;
    }
    if (usage == USAGE_TEXCOORD && uindex < 16u) {
        *out_loc = kLocTexcoordBase + uindex;
        return true;
    }
    if (usage == USAGE_FOG && uindex == 0u) {
        *out_loc = kLocFog;
        return true;
    }
    return false;
}

struct Operand {
    uint32_t token     = 0;
    uint32_t rel_token = 0;
    bool     has_rel   = false;
    uint32_t rtype     = 0;
    uint32_t rnum      = 0;
};

struct Instruction {
    uint32_t             op         = 0;
    uint32_t             spec       = 0;
    bool                 predicated = false;
    std::vector<Operand> ops;
};

struct DefFloat {
    uint32_t idx     = 0;
    uint32_t bits[4] = {};
};

struct DefInt {
    uint32_t idx     = 0;
    int32_t  vals[4] = {};
};

struct DefBool {
    uint32_t idx = 0;
    bool     val = false;
};

struct DeclSemantic {
    bool     declared = false;
    uint32_t usage    = 0;
    uint32_t uindex   = 0;
    bool     centroid = false;
};

struct SamplerDecl {
    bool     declared = false;
    uint32_t stype    = SAMP_2D;
};

struct ParsedShader {
    bool     is_ps             = false;
    uint32_t major             = 3;
    uint32_t minor             = 0;
    uint32_t dword_len         = 0;
    uint64_t hash64            = 0;

    uint32_t max_temp          = 0;
    bool     uses_temp         = false;
    bool     uses_a0           = false;
    bool     uses_aL           = false;
    bool     uses_rel_const    = false;
    bool     uses_vpos         = false;
    bool     uses_vface        = false;
    bool     writes_depth      = false;

    uint32_t input_mask        = 0;
    uint32_t output_mask       = 0;
    uint32_t sampler_mask      = 0;
    uint32_t cube_sampler_mask = 0;
    uint32_t vol_sampler_mask  = 0;
    uint32_t max_const_reg     = 0;
    uint32_t vs_out_loc_mask   = 0;
    uint32_t ps_in_loc_mask    = 0;
    uint32_t local_vpos_samp_mask = 0;
    uint16_t vpos_uv_scale_reg[16]{};
    uint8_t  vpos_uv_scale_cx[16]{};
    uint8_t  vpos_uv_scale_cy[16]{};
    uint8_t  direct_uv_loc[16]{
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu
    };
    uint32_t vs_screen_uv_loc_mask = 0;

    std::array<DeclSemantic, 16>           in_decls{};
    std::array<DeclSemantic, 16>           out_decls{};
    std::array<SamplerDecl, 16>            samplers{};
    std::unordered_map<uint32_t, DefFloat> def_floats;
    std::unordered_map<uint32_t, DefInt>   def_ints;
    std::unordered_map<uint32_t, DefBool>  def_bools;
    std::vector<Instruction>               insns;
};

struct RegDefSet {
    std::vector<uint16_t> defs;
    bool merge_from(const RegDefSet &other);
    void add_def(uint16_t d);
};

struct ReadTempEntry {
    uint32_t                  reg = 0;
    std::array<RegDefSet, 4>  comps{};
};

/*
 * DualBank SSA FP16 taint analyzer for SM2/SM3 Pixel Shaders.
 * Matches metal_shader.cpp rules, with the added Adreno optimization that
 * when disable_depth_out == true, REG_DEPTHOUT writes do NOT seed FP32 taint.
 */
struct Fp16Analysis {
    bool                                      enabled           = false;
    uint32_t                                  num_temps         = 0;
    bool                                      any_r_temp        = false;
    bool                                      any_hr_temp       = false;
    std::vector<std::vector<ReadTempEntry>>   insn_temp_reads;
    std::vector<uint8_t>                      is_fp32_sink_def;
    std::vector<std::array<uint8_t, 6>>       is_fp32_sink_read;
    std::vector<uint8_t>                      is_fp32_out;
    std::vector<std::array<uint8_t, 4>>       def_bank;

    const RegDefSet *find_rdef(size_t insn_idx, uint32_t rnum, uint32_t comp) const;
    bool is_ps_reg_allowed(const ParsedShader &ps, uint32_t ps_allowed_loc_mask,
                           uint32_t rtype, uint32_t rnum) const;
    bool is_ps_input_fp16(const ParsedShader &ps, uint32_t rnum) const;
    bool is_operand_fp32(const ParsedShader &ps, uint32_t ps_allowed_loc_mask,
                         size_t insn_idx, size_t op_idx, uint32_t lane_mask,
                         bool adreno_relaxed_fp16 = false) const;
    bool can_exec_fp16(const ParsedShader &ps, uint32_t ps_allowed_loc_mask,
                       size_t insn_idx, bool adreno_relaxed_fp16 = false) const;

    void analyze(const ParsedShader &ps,
                 uint32_t ps_allowed_loc_mask,
                 uint32_t ps_fp32_rt_mask,
                 bool disable_depth_out,
                 bool adreno_relaxed_fp16 = false,
                 uint32_t fp32_sampler_mask = 0u);
};

uint32_t fallback_sm2_op_dwords(uint32_t op);
uint32_t operand_needed_lanes(const Instruction &insn, size_t op_idx);
bool     insn_has_dst(uint32_t op);
bool     is_inherent_fp32_math_op(uint32_t op);
uint32_t matrix_rows_for_op(uint32_t op);
bool     is_def_float_fp16_safe(const DefFloat &df, uint32_t swiz, uint32_t lane_mask);

uint64_t hash_bytecode(const uint32_t *bytecode, uint32_t max_dwords, uint32_t *out_dwords);

bool parse_bytecode(const uint32_t *bc,
                    uint32_t max_dwords,
                    int is_ps_arg,
                    ParsedShader &ps,
                    std::string &err);

} /* namespace gta4::sm3 */

#endif /* GTA4_SM3_IR_H */
