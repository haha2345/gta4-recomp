/*
 * runtime/d3d9_bridge/vulkan_shader_spv.cpp
 *
 * Self-contained Direct3D 9 SM2.0 / SM3.0 -> SPIR-V 1.5 binary emitter and
 * built-in helper SPIR-V generator for Adreno 840 / Vulkan 1.2-1.4.
 */
#include "vulkan_shader_spv.h"
#include "sm3_ir.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {

using namespace gta4::sm3;

/* ============================================================================
 * SPIR-V 1.5 Constants & Minimal Binary Word Builder
 * ============================================================================ */
static constexpr uint32_t SPV_MAGIC          = 0x07230203u;
static constexpr uint32_t SPV_VERSION_1_5    = 0x00010500u;
static constexpr uint32_t kTranslatorAbi     = GTA4_VK_TRANSLATOR_ABI;

enum SpvOp : uint32_t {
    SpvOpExtInstImport          = 11,
    SpvOpExtInst                = 12,
    SpvOpMemoryModel            = 14,
    SpvOpEntryPoint             = 15,
    SpvOpExecutionMode          = 16,
    SpvOpCapability             = 17,
    SpvOpTypeVoid               = 19,
    SpvOpTypeBool               = 20,
    SpvOpTypeInt                = 21,
    SpvOpTypeFloat              = 22,
    SpvOpTypeVector             = 23,
    SpvOpTypeImage              = 25,
    SpvOpTypeSampledImage       = 27,
    SpvOpTypeArray              = 28,
    SpvOpTypeStruct             = 30,
    SpvOpTypePointer            = 32,
    SpvOpTypeFunction           = 33,
    SpvOpConstantTrue           = 41,
    SpvOpConstantFalse          = 42,
    SpvOpConstant               = 43,
    SpvOpConstantComposite      = 44,
    SpvOpFunction               = 54,
    SpvOpFunctionEnd            = 56,
    SpvOpVariable               = 59,
    SpvOpLoad                   = 61,
    SpvOpStore                  = 62,
    SpvOpAccessChain            = 65,
    SpvOpDecorate               = 71,
    SpvOpMemberDecorate         = 72,
    SpvOpVectorShuffle          = 79,
    SpvOpCompositeConstruct     = 80,
    SpvOpCompositeExtract       = 81,
    SpvOpImageSampleImplicitLod     = 87,
    SpvOpImageSampleExplicitLod     = 88,
    SpvOpImageSampleDrefImplicitLod = 89,
    SpvOpImageSampleDrefExplicitLod = 90,
    SpvOpImageRead                  = 98,
    SpvOpImage                      = 100,
    SpvOpImageQuerySizeLod          = 103,
    SpvOpConvertFToS            = 110,
    SpvOpConvertSToF            = 111,
    SpvOpConvertUToF            = 112,
    SpvOpFNegate                = 127,
    SpvOpIAdd                   = 128,
    SpvOpFAdd                   = 129,
    SpvOpFSub                   = 131,
    SpvOpFMul                   = 133,
    SpvOpFDiv                   = 136,
    SpvOpVectorTimesScalar      = 142,
    SpvOpDot                    = 148,
    SpvOpAny                    = 154,
    SpvOpLogicalOr              = 166,
    SpvOpLogicalAnd             = 167,
    SpvOpLogicalNot             = 168,
    SpvOpSelect                 = 169,
    SpvOpIEqual                 = 170,
    SpvOpINotEqual              = 171,
    SpvOpSLessThan              = 177,
    SpvOpFOrdEqual              = 180,
    SpvOpFOrdNotEqual           = 182,
    SpvOpFOrdLessThan           = 184,
    SpvOpFOrdGreaterThan        = 186,
    SpvOpFOrdLessThanEqual      = 188,
    SpvOpFOrdGreaterThanEqual   = 190,
    SpvOpShiftRightLogical      = 194,
    SpvOpShiftLeftLogical       = 196,
    SpvOpBitwiseAnd             = 199,
    SpvOpDPdx                   = 207,
    SpvOpDPdy                   = 208,
    SpvOpLoopMerge              = 246,
    SpvOpSelectionMerge         = 247,
    SpvOpLabel                  = 248,
    SpvOpBranch                 = 249,
    SpvOpBranchConditional      = 250,
    SpvOpKill                   = 252,
    SpvOpReturn                 = 253
};

enum SpvStorage : uint32_t {
    SC_UniformConstant = 0,
    SC_Input           = 1,
    SC_Uniform         = 2,
    SC_Output          = 3,
    SC_Function        = 7,
    SC_PushConstant    = 9
};

enum SpvDecoration : uint32_t {
    DecRelaxedPrecision = 0,
    DecBlock            = 2,
    DecArrayStride      = 6,
    DecBuiltIn          = 11,
    DecCentroid         = 16,
    DecLocation         = 30,
    DecBinding          = 33,
    DecDescriptorSet    = 34,
    DecOffset           = 35,
    DecInputAttachmentIndex = 43
};

enum SpvBuiltIn : uint32_t {
    BuiltInPosition     = 0,
    BuiltInPointSize    = 1,
    BuiltInClipDistance = 3,
    BuiltInFragCoord    = 15,
    BuiltInPointCoord   = 16,
    BuiltInFrontFacing  = 17,
    BuiltInVertexIndex  = 42
};

enum SpvExecModel : uint32_t {
    EM_Vertex   = 0,
    EM_Fragment = 4
};

enum SpvExecMode : uint32_t {
    ExecModeOriginUpperLeft = 7,
    ExecModeDepthReplacing  = 12
};

enum SpvDim : uint32_t {
    Dim2D          = 1,
    Dim3D          = 2,
    DimCube        = 3,
    DimSubpassData = 6
};

enum SpvImgOp : uint32_t {
    ImgOpBias = 0x1,
    ImgOpLod  = 0x2,
    ImgOpGrad = 0x4
};

enum Glsl450 : uint32_t {
    GLSL_RoundEven   = 2,
    GLSL_FAbs        = 4,
    GLSL_FSign       = 6,
    GLSL_Floor       = 8,
    GLSL_Fract       = 10,
    GLSL_Sin         = 13,
    GLSL_Cos         = 14,
    GLSL_Pow         = 26,
    GLSL_Exp2        = 29, /* 28 is Log (ln); 29 is Exp2 (2^x) in GLSL.std.450! */
    GLSL_Log2        = 30,
    GLSL_Sqrt        = 31,
    GLSL_InverseSqrt = 32,
    GLSL_FMin        = 37,
    GLSL_FMax        = 40,
    GLSL_FClamp      = 43,
    GLSL_SClamp      = 44,
    GLSL_FMix        = 46,
    GLSL_Fma         = 50,
    GLSL_Cross       = 68,
    GLSL_NMin        = 79,
    GLSL_NMax        = 80,
    GLSL_NClamp      = 81
};

static inline void append_str(std::vector<uint32_t> &out, const char *s) {
    size_t len = std::strlen(s) + 1u;
    size_t words = (len + 3u) / 4u;
    size_t base = out.size();
    out.resize(base + words, 0u);
    std::memcpy(out.data() + base, s, len);
}

static inline void emit_inst(std::vector<uint32_t> &sec, uint32_t op, std::initializer_list<uint32_t> ops) {
    uint32_t wc = static_cast<uint32_t>(1u + ops.size());
    sec.push_back((wc << 16) | op);
    for (uint32_t w : ops) sec.push_back(w);
}

static inline void emit_inst_vec(std::vector<uint32_t> &sec, uint32_t op, const std::vector<uint32_t> &ops) {
    uint32_t wc = static_cast<uint32_t>(1u + ops.size());
    sec.push_back((wc << 16) | op);
    sec.insert(sec.end(), ops.begin(), ops.end());
}

static inline uint32_t f32_bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4u);
    return u;
}

class SpvModule {
public:
    uint32_t next_id_ = 1u;
    uint32_t id_glsl_ = 0u;
    uint32_t id_main_ = 0u;

    std::vector<uint32_t> sec_caps_;
    std::vector<uint32_t> sec_ext_;
    std::vector<uint32_t> sec_entry_;
    std::vector<uint32_t> sec_mode_;
    std::vector<uint32_t> sec_annot_;
    std::vector<uint32_t> sec_types_;
    std::vector<uint32_t> sec_vars_;
    std::vector<uint32_t> sec_body_;

    std::vector<uint32_t> interface_vars_;
    bool block_terminated_ = false;
    bool emit_relaxed_     = true;

    /* Deduplicated type IDs */
    uint32_t t_void_ = 0, t_bool_ = 0, t_i32_ = 0, t_u32_ = 0, t_f32_ = 0;
    uint32_t t_v2f32_ = 0, t_v3f32_ = 0, t_v4f32_ = 0;
    uint32_t t_v2b_ = 0, t_v3b_ = 0, t_v4b_ = 0;
    uint32_t t_v2i32_ = 0, t_v4i32_ = 0, t_fn_void_ = 0;
    uint32_t t_img_subpass_ = 0;
    bool     cap_input_att_ = false;
    bool     cap_img_query_ = false;
    std::unordered_map<uint64_t, uint32_t> ptr_types_;
    std::unordered_map<uint64_t, uint32_t> arr_types_;
    std::unordered_map<uint32_t, uint32_t> img_types_;
    std::unordered_map<uint32_t, uint32_t> depth_img_types_;
    std::unordered_map<uint32_t, uint32_t> samp_img_types_;
    std::unordered_map<uint32_t, uint32_t> samp_depth_img_types_;

    /* Deduplicated constants */
    std::unordered_map<uint32_t, uint32_t> c_f32_;
    std::unordered_map<uint32_t, uint32_t> c_u32_;
    std::unordered_map<uint32_t, uint32_t> c_i32_;
    uint32_t c_true_ = 0, c_false_ = 0;
    std::unordered_map<uint64_t, uint32_t> c_v4f32_splat_;
    std::unordered_map<uint64_t, uint32_t> c_vec_const_;
    struct V4Key {
        uint32_t a, b, c, d;
        bool operator==(const V4Key &o) const { return a == o.a && b == o.b && c == o.c && d == o.d; }
    };
    struct V4Hash {
        size_t operator()(const V4Key &k) const {
            size_t h = k.a;
            h = h * 1315423911u ^ k.b;
            h = h * 1315423911u ^ k.c;
            h = h * 1315423911u ^ k.d;
            return h;
        }
    };
    std::unordered_map<V4Key, uint32_t, V4Hash> c_v4f32_;
    std::unordered_map<V4Key, uint32_t, V4Hash> c_v4i32_;

    /* Push constant state */
    uint32_t pc_var_ = 0;
    uint32_t pc_struct_ = 0;

    explicit SpvModule(bool emit_relaxed) : emit_relaxed_(emit_relaxed) {
        emit_inst(sec_caps_, SpvOpCapability, {1u}); /* Shader */
        id_glsl_ = alloc_id();
        std::vector<uint32_t> ext{id_glsl_};
        append_str(ext, "GLSL.std.450");
        emit_inst_vec(sec_ext_, SpvOpExtInstImport, ext);
        init_core_types();
        id_main_ = alloc_id();
    }

    uint32_t alloc_id() { return next_id_++; }

    void init_core_types() {
        t_void_ = alloc_id(); emit_inst(sec_types_, SpvOpTypeVoid, {t_void_});
        t_bool_ = alloc_id(); emit_inst(sec_types_, SpvOpTypeBool, {t_bool_});
        t_i32_  = alloc_id(); emit_inst(sec_types_, SpvOpTypeInt, {t_i32_, 32u, 1u});
        t_u32_  = alloc_id(); emit_inst(sec_types_, SpvOpTypeInt, {t_u32_, 32u, 0u});
        t_f32_  = alloc_id(); emit_inst(sec_types_, SpvOpTypeFloat, {t_f32_, 32u});
        t_v2f32_ = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v2f32_, t_f32_, 2u});
        t_v3f32_ = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v3f32_, t_f32_, 3u});
        t_v4f32_ = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v4f32_, t_f32_, 4u});
        t_v2b_   = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v2b_, t_bool_, 2u});
        t_v3b_   = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v3b_, t_bool_, 3u});
        t_v4b_   = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v4b_, t_bool_, 4u});
        t_v2i32_ = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v2i32_, t_i32_, 2u});
        t_v4i32_ = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v4i32_, t_i32_, 4u});
        t_fn_void_ = alloc_id(); emit_inst(sec_types_, SpvOpTypeFunction, {t_fn_void_, t_void_});
    }

    uint32_t ptr_type(uint32_t sc, uint32_t elem_type) {
        uint64_t key = (static_cast<uint64_t>(sc) << 32) | elem_type;
        auto it = ptr_types_.find(key);
        if (it != ptr_types_.end()) return it->second;
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpTypePointer, {id, sc, elem_type});
        ptr_types_[key] = id;
        return id;
    }

    uint32_t arr_type(uint32_t elem_type, uint32_t len, uint32_t stride = 0u) {
        uint64_t key = (static_cast<uint64_t>(elem_type) << 32) | len;
        key ^= static_cast<uint64_t>(stride) * 0x9e3779b9u;
        auto it = arr_types_.find(key);
        if (it != arr_types_.end()) return it->second;
        uint32_t len_id = const_u32(len);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpTypeArray, {id, elem_type, len_id});
        if (stride > 0u) emit_inst(sec_annot_, SpvOpDecorate, {id, DecArrayStride, stride});
        arr_types_[key] = id;
        return id;
    }

    uint32_t sampled_img_type(uint32_t dim) {
        auto it = samp_img_types_.find(dim);
        if (it != samp_img_types_.end()) return it->second;
        uint32_t img = alloc_id();
        emit_inst(sec_types_, SpvOpTypeImage, {img, t_f32_, dim, 0u, 0u, 0u, 1u, 0u});
        img_types_[dim] = img;
        uint32_t si = alloc_id();
        emit_inst(sec_types_, SpvOpTypeSampledImage, {si, img});
        samp_img_types_[dim] = si;
        return si;
    }

    uint32_t sampled_depth_img_type(uint32_t dim) {
        auto it = samp_depth_img_types_.find(dim);
        if (it != samp_depth_img_types_.end()) return it->second;
        uint32_t img = alloc_id();
        emit_inst(sec_types_, SpvOpTypeImage, {img, t_f32_, dim, 1u, 0u, 0u, 1u, 0u});
        depth_img_types_[dim] = img;
        uint32_t si = alloc_id();
        emit_inst(sec_types_, SpvOpTypeSampledImage, {si, img});
        samp_depth_img_types_[dim] = si;
        return si;
    }

    uint32_t query_tex_inv_size_2d(uint32_t si, bool is_depth) {
        if (!cap_img_query_) {
            emit_inst(sec_caps_, SpvOpCapability, {50u}); /* ImageQuery */
            cap_img_query_ = true;
        }
        uint32_t img_ty = is_depth ? depth_img_types_[Dim2D] : img_types_[Dim2D];
        uint32_t raw_img = alloc_id();
        emit_inst(sec_body_, SpvOpImage, {img_ty, raw_img, si});
        uint32_t sz_i = alloc_id();
        emit_inst(sec_body_, SpvOpImageQuerySizeLod, {t_v2i32_, sz_i, raw_img, const_i32(0)});
        uint32_t sz_f = unop(SpvOpConvertSToF, t_v2f32_, sz_i);
        uint32_t safe_sz = ext(GLSL_NMax, t_v2f32_, {sz_f, const_v2f32(1.0f, 1.0f)});
        return binop(SpvOpFDiv, t_v2f32_, const_v2f32(1.0f, 1.0f), safe_sz);
    }

    uint32_t vec_f32_type(uint32_t n) const {
        if (n == 1u) return t_f32_;
        if (n == 2u) return t_v2f32_;
        if (n == 3u) return t_v3f32_;
        return t_v4f32_;
    }

    uint32_t vec_b_type(uint32_t n) const {
        if (n == 1u) return t_bool_;
        if (n == 2u) return t_v2b_;
        if (n == 3u) return t_v3b_;
        return t_v4b_;
    }

    uint32_t const_bool(bool v) {
        if (v) {
            if (!c_true_) { c_true_ = alloc_id(); emit_inst(sec_types_, SpvOpConstantTrue, {t_bool_, c_true_}); }
            return c_true_;
        }
        if (!c_false_) { c_false_ = alloc_id(); emit_inst(sec_types_, SpvOpConstantFalse, {t_bool_, c_false_}); }
        return c_false_;
    }

    uint32_t const_u32(uint32_t v) {
        auto it = c_u32_.find(v);
        if (it != c_u32_.end()) return it->second;
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstant, {t_u32_, id, v});
        c_u32_[v] = id;
        return id;
    }

    uint32_t const_i32(int32_t v) {
        uint32_t bits = static_cast<uint32_t>(v);
        auto it = c_i32_.find(bits);
        if (it != c_i32_.end()) return it->second;
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstant, {t_i32_, id, bits});
        c_i32_[bits] = id;
        return id;
    }

    uint32_t const_f32_bits(uint32_t bits) {
        auto it = c_f32_.find(bits);
        if (it != c_f32_.end()) return it->second;
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstant, {t_f32_, id, bits});
        c_f32_[bits] = id;
        return id;
    }

    uint32_t const_f32(float f) { return const_f32_bits(f32_bits(f)); }

    uint32_t const_v4f32_bits(uint32_t b0, uint32_t b1, uint32_t b2, uint32_t b3) {
        V4Key k{b0, b1, b2, b3};
        auto it = c_v4f32_.find(k);
        if (it != c_v4f32_.end()) return it->second;
        uint32_t i0 = const_f32_bits(b0);
        uint32_t i1 = const_f32_bits(b1);
        uint32_t i2 = const_f32_bits(b2);
        uint32_t i3 = const_f32_bits(b3);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstantComposite, {t_v4f32_, id, i0, i1, i2, i3});
        c_v4f32_[k] = id;
        return id;
    }

    uint32_t const_v4f32(float x, float y, float z, float w) {
        return const_v4f32_bits(f32_bits(x), f32_bits(y), f32_bits(z), f32_bits(w));
    }

    uint32_t const_v4f32_splat(float x) {
        uint32_t b = f32_bits(x);
        return const_v4f32_bits(b, b, b, b);
    }

    uint32_t const_v2f32(float x, float y) {
        uint32_t bx = f32_bits(x), by = f32_bits(y);
        uint64_t k = (static_cast<uint64_t>(bx) << 32) | by;
        auto it = c_vec_const_.find(k ^ 0x3C3CC3C3u);
        if (it != c_vec_const_.end()) return it->second;
        uint32_t i0 = const_f32_bits(bx), i1 = const_f32_bits(by);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstantComposite, {t_v2f32_, id, i0, i1});
        c_vec_const_[k ^ 0x3C3CC3C3u] = id;
        return id;
    }

    uint32_t const_v3f32_splat(float x) {
        uint32_t b = f32_bits(x);
        uint64_t k = (static_cast<uint64_t>(b) << 32) | (b ^ 0x5A5AA5A5u);
        auto it = c_vec_const_.find(k);
        if (it != c_vec_const_.end()) return it->second;
        uint32_t i0 = const_f32_bits(b);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstantComposite, {t_v3f32_, id, i0, i0, i0});
        c_vec_const_[k] = id;
        return id;
    }

    uint32_t make_v2_bool(uint32_t x, uint32_t y) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v2b_, id, x, y});
        return id;
    }

    uint32_t const_v2i32(int32_t x, int32_t y) {
        uint64_t k = (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) | static_cast<uint32_t>(y);
        auto it = c_vec_const_.find(k ^ 0xA5A55A5Au);
        if (it != c_vec_const_.end()) return it->second;
        uint32_t i0 = const_i32(x), i1 = const_i32(y);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstantComposite, {t_v2i32_, id, i0, i1});
        c_vec_const_[k ^ 0xA5A55A5Au] = id;
        return id;
    }

    uint32_t const_v4i32(int32_t x, int32_t y, int32_t z, int32_t w) {
        V4Key k{static_cast<uint32_t>(x), static_cast<uint32_t>(y),
                static_cast<uint32_t>(z), static_cast<uint32_t>(w)};
        auto it = c_v4i32_.find(k);
        if (it != c_v4i32_.end()) return it->second;
        uint32_t i0 = const_i32(x), i1 = const_i32(y), i2 = const_i32(z), i3 = const_i32(w);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstantComposite, {t_v4i32_, id, i0, i1, i2, i3});
        c_v4i32_[k] = id;
        return id;
    }

    void decorate(uint32_t id, uint32_t dec) {
        emit_inst(sec_annot_, SpvOpDecorate, {id, dec});
    }
    void decorate(uint32_t id, uint32_t dec, uint32_t arg) {
        emit_inst(sec_annot_, SpvOpDecorate, {id, dec, arg});
    }
    void member_decorate(uint32_t st, uint32_t mem, uint32_t dec, uint32_t arg) {
        emit_inst(sec_annot_, SpvOpMemberDecorate, {st, mem, dec, arg});
    }
    void relaxed(uint32_t id, bool want_fp16) {
        if (emit_relaxed_ && want_fp16) decorate(id, DecRelaxedPrecision);
    }

    uint32_t add_global_var(uint32_t sc, uint32_t elem_type) {
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpVariable, {ptr_type(sc, elem_type), id, sc});
        interface_vars_.push_back(id);
        return id;
    }

    uint32_t add_func_var(uint32_t elem_type, uint32_t init_const_id = 0u, bool want_fp16 = false) {
        uint32_t id = alloc_id();
        if (init_const_id != 0u) {
            emit_inst(sec_vars_, SpvOpVariable, {ptr_type(SC_Function, elem_type), id, SC_Function, init_const_id});
        } else {
            emit_inst(sec_vars_, SpvOpVariable, {ptr_type(SC_Function, elem_type), id, SC_Function});
        }
        relaxed(id, want_fp16);
        return id;
    }

    void ensure_push_constants() {
        if (pc_var_) return;
        pc_struct_ = alloc_id();
        emit_inst(sec_types_, SpvOpTypeStruct, {
            pc_struct_,
            t_v2f32_, /* 0: vs_inv_vp */
            t_u32_,   /* 1: vs_bool_mask */
            t_u32_,   /* 2: vs_dec3n_attr_mask */
            t_v2f32_, /* 3: vs_jitter_ndc */
            t_f32_,   /* 4: ps_alpha_ref */
            t_u32_,   /* 5: ps_bool_mask */
            t_u32_,   /* 6: ps_sampler_dref_mask */
            t_u32_,   /* 7: ps_sampler_proj_mask */
            t_v2f32_, /* 8: ps_vpos_scale */
            t_u32_,   /* 9: ps_alpha_func */
            t_u32_,   /* 10: vs_clip_plane_mask */
            t_f32_,   /* 11: vs_point_size */
            t_f32_,   /* 12: vs_point_max */
            t_v2f32_  /* 13: ps_rt_uv_scale */
        });
        decorate(pc_struct_, DecBlock);
        static const uint32_t kOffs[14] = {0, 8, 12, 16, 24, 28, 32, 36, 40, 48, 52, 56, 60, 64};
        for (uint32_t m = 0; m < 14u; ++m) member_decorate(pc_struct_, m, DecOffset, kOffs[m]);
        pc_var_ = add_global_var(SC_PushConstant, pc_struct_);
    }

    uint32_t load_pc(uint32_t member_idx, uint32_t res_type) {
        ensure_push_constants();
        uint32_t p = alloc_id();
        emit_inst(sec_body_, SpvOpAccessChain, {ptr_type(SC_PushConstant, res_type), p, pc_var_, const_i32(static_cast<int32_t>(member_idx))});
        uint32_t v = alloc_id();
        emit_inst(sec_body_, SpvOpLoad, {res_type, v, p});
        return v;
    }

    uint32_t add_ubo(uint32_t set, uint32_t binding, uint32_t vec4_count) {
        const uint32_t n_f    = (vec4_count > 0u) ? vec4_count : 1u;
        const uint32_t off_i  = n_f * 16u;
        const uint32_t off_cp = off_i + 16u * 16u;
        uint32_t arr_f  = arr_type(t_v4f32_, n_f, 16u);
        uint32_t arr_i  = arr_type(t_v4i32_, 16u, 16u);
        uint32_t arr_cp = arr_type(t_v4f32_, 6u, 16u);
        uint32_t st     = alloc_id();
        emit_inst(sec_types_, SpvOpTypeStruct, {st, arr_f, arr_i, arr_cp});
        decorate(st, DecBlock);
        member_decorate(st, 0u, DecOffset, 0u);
        member_decorate(st, 1u, DecOffset, off_i);
        member_decorate(st, 2u, DecOffset, off_cp);
        uint32_t var = add_global_var(SC_Uniform, st);
        decorate(var, DecDescriptorSet, set);
        decorate(var, DecBinding, binding);
        return var;
    }

    uint32_t add_sampler(uint32_t set, uint32_t binding, uint32_t dim, bool is_depth_cmp = false) {
        uint32_t var = add_global_var(SC_UniformConstant,
                                      is_depth_cmp ? sampled_depth_img_type(dim) : sampled_img_type(dim));
        decorate(var, DecDescriptorSet, set);
        decorate(var, DecBinding, binding);
        return var;
    }

    uint32_t subpass_img_type() {
        if (!cap_input_att_) {
            emit_inst(sec_caps_, SpvOpCapability, {40u}); /* InputAttachment */
            cap_input_att_ = true;
        }
        if (!t_img_subpass_) {
            t_img_subpass_ = alloc_id();
            emit_inst(sec_types_, SpvOpTypeImage, {t_img_subpass_, t_f32_, DimSubpassData, 0u, 0u, 0u, 2u, 0u});
        }
        return t_img_subpass_;
    }

    uint32_t add_input_attachment(uint32_t set, uint32_t binding, bool has_ia_idx, uint32_t ia_idx) {
        uint32_t var = add_global_var(SC_UniformConstant, subpass_img_type());
        decorate(var, DecDescriptorSet, set);
        decorate(var, DecBinding, binding);
        if (has_ia_idx) {
            decorate(var, DecInputAttachmentIndex, ia_idx);
        }
        return var;
    }

    uint32_t load_var(uint32_t ty, uint32_t var, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpLoad, {ty, id, var});
        relaxed(id, fp16);
        return id;
    }

    void store_var(uint32_t var, uint32_t val) {
        emit_inst(sec_body_, SpvOpStore, {var, val});
    }

    uint32_t extract(uint32_t ty, uint32_t vec, uint32_t comp, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeExtract, {ty, id, vec, comp});
        relaxed(id, fp16);
        return id;
    }

    uint32_t splat_v4(uint32_t scalar, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v4f32_, id, scalar, scalar, scalar, scalar});
        relaxed(id, fp16);
        return id;
    }

    uint32_t make_v4(uint32_t x, uint32_t y, uint32_t z, uint32_t w, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v4f32_, id, x, y, z, w});
        relaxed(id, fp16);
        return id;
    }

    uint32_t make_v2(uint32_t x, uint32_t y, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v2f32_, id, x, y});
        relaxed(id, fp16);
        return id;
    }

    uint32_t make_v3(uint32_t x, uint32_t y, uint32_t z, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v3f32_, id, x, y, z});
        relaxed(id, fp16);
        return id;
    }

    uint32_t shuffle(uint32_t res_ty, uint32_t v0, uint32_t v1, std::initializer_list<uint32_t> comps, bool fp16 = false) {
        std::vector<uint32_t> ops{res_ty, alloc_id(), v0, v1};
        uint32_t id = ops[1];
        for (uint32_t c : comps) ops.push_back(c);
        emit_inst_vec(sec_body_, SpvOpVectorShuffle, ops);
        relaxed(id, fp16);
        return id;
    }

    uint32_t binop(uint32_t op, uint32_t ty, uint32_t a, uint32_t b, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, op, {ty, id, a, b});
        relaxed(id, fp16);
        return id;
    }

    uint32_t unop(uint32_t op, uint32_t ty, uint32_t a, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, op, {ty, id, a});
        relaxed(id, fp16);
        return id;
    }

    uint32_t ext(uint32_t glsl_op, uint32_t ty, std::initializer_list<uint32_t> args, bool fp16 = false) {
        std::vector<uint32_t> ops{ty, alloc_id(), id_glsl_, glsl_op};
        uint32_t id = ops[1];
        for (uint32_t a : args) ops.push_back(a);
        emit_inst_vec(sec_body_, SpvOpExtInst, ops);
        relaxed(id, fp16);
        return id;
    }

    uint32_t select_val(uint32_t ty, uint32_t cond, uint32_t t_val, uint32_t f_val, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpSelect, {ty, id, cond, t_val, f_val});
        relaxed(id, fp16);
        return id;
    }

    void emit_label(uint32_t lbl) {
        emit_inst(sec_body_, SpvOpLabel, {lbl});
        block_terminated_ = false;
    }

    void emit_branch(uint32_t target) {
        if (!block_terminated_) {
            emit_inst(sec_body_, SpvOpBranch, {target});
            block_terminated_ = true;
        }
    }

    void emit_cond_branch(uint32_t cond, uint32_t t_lbl, uint32_t f_lbl) {
        if (!block_terminated_) {
            emit_inst(sec_body_, SpvOpBranchConditional, {cond, t_lbl, f_lbl});
            block_terminated_ = true;
        }
    }

    void emit_kill_if(uint32_t cond) {
        if (block_terminated_) return;
        uint32_t kill_lbl = alloc_id();
        uint32_t cont_lbl = alloc_id();
        emit_inst(sec_body_, SpvOpSelectionMerge, {cont_lbl, 0u});
        emit_cond_branch(cond, kill_lbl, cont_lbl);
        emit_label(kill_lbl);
        emit_inst(sec_body_, SpvOpKill, {});
        block_terminated_ = true;
        emit_label(cont_lbl);
    }

    void finalize(SpvExecModel model, std::vector<uint32_t> &out) {
        std::vector<uint32_t> ep{static_cast<uint32_t>(model), id_main_};
        append_str(ep, "main");
        for (uint32_t v : interface_vars_) ep.push_back(v);
        emit_inst_vec(sec_entry_, SpvOpEntryPoint, ep);

        if (model == EM_Fragment) {
            emit_inst(sec_mode_, SpvOpExecutionMode, {id_main_, ExecModeOriginUpperLeft});
        }

        uint32_t entry_lbl = alloc_id();
        out.clear();
        out.push_back(SPV_MAGIC);
        out.push_back(SPV_VERSION_1_5);
        out.push_back(0u);
        uint32_t bound_idx = static_cast<uint32_t>(out.size());
        out.push_back(0u); /* patched below */
        out.push_back(0u);

        out.insert(out.end(), sec_caps_.begin(), sec_caps_.end());
        out.insert(out.end(), sec_ext_.begin(), sec_ext_.end());
        emit_inst(out, SpvOpMemoryModel, {0u /* Logical */, 1u /* GLSL450 */});
        out.insert(out.end(), sec_entry_.begin(), sec_entry_.end());
        out.insert(out.end(), sec_mode_.begin(), sec_mode_.end());
        out.insert(out.end(), sec_annot_.begin(), sec_annot_.end());
        out.insert(out.end(), sec_types_.begin(), sec_types_.end());

        /* Function header + %entry + all Function OpVariables + body */
        emit_inst(out, SpvOpFunction, {t_void_, id_main_, 0u /* None */, t_fn_void_});
        emit_inst(out, SpvOpLabel, {entry_lbl});
        out.insert(out.end(), sec_vars_.begin(), sec_vars_.end());
        out.insert(out.end(), sec_body_.begin(), sec_body_.end());
        if (!block_terminated_) {
            emit_inst(out, SpvOpReturn, {});
        }
        emit_inst(out, SpvOpFunctionEnd, {});

        out[bound_idx] = next_id_;
    }
};

/* ============================================================================
 * SM3 -> SPIR-V Compiler
 * ============================================================================ */
class Sm3SpvCompiler {
public:
    Sm3SpvCompiler(const ParsedShader &ps, const gta4_vk_spv_options_t &opts)
        : ps_(ps),
          opts_(opts),
          mod_(opts.disable_fp16 == 0) {}

    bool compile(std::vector<uint32_t> &out_words,
                 uint32_t &out_ubo_vec4s,
                 bool &out_emitted_depth,
                 uint32_t &out_total_insns,
                 uint32_t &out_fp16_insns,
                 std::string &err) {
        const bool disable_depth = (opts_.disable_depth_out != 0);
        const bool allow_fp16    = (opts_.disable_fp16 == 0);
        const bool adreno_fp16   = allow_fp16 && (opts_.strict_fp16_taint == 0);
        if (ps_.is_ps && allow_fp16) {
            const uint32_t fp32_samps = opts_.depth_sampler_mask | opts_.local_read_depth_mask;
            fp16_.analyze(ps_, opts_.ps_allowed_loc_mask, opts_.ps_fp32_rt_mask, disable_depth, adreno_fp16, fp32_samps);
        }

        bool uses_dyn_int = false;
        for (const auto &insn : ps_.insns) {
            if (insn.op == OP_REP && !insn.ops.empty()) {
                if (ps_.def_ints.find(insn.ops[0].rnum) == ps_.def_ints.end()) {
                    uses_dyn_int = true;
                    break;
                }
            } else if (insn.op == OP_LOOP && insn.ops.size() >= 2u) {
                if (ps_.def_ints.find(insn.ops[1].rnum) == ps_.def_ints.end()) {
                    uses_dyn_int = true;
                    break;
                }
            }
        }

        const uint32_t max_allowed_regs = ps_.is_ps ? GTA4_VK_MAX_PS_CONST_REGS : GTA4_VK_MAX_VS_CONST_REGS;
        ubo_vec4s_ = (ps_.uses_rel_const || ps_.max_const_reg == 0u)
            ? max_allowed_regs
            : std::min(max_allowed_regs, ps_.max_const_reg);
        out_ubo_vec4s = ubo_vec4s_;
        out_emitted_depth = ps_.is_ps && ps_.writes_depth && !disable_depth;

        /* Always emit UBO if shader reads any non-def c# register, dynamic i# loop count, or clip planes */
        const bool need_clip_ubo = (!ps_.is_ps && opts_.enable_clip_distance != 0);
        if (ps_.max_const_reg > 0u || ps_.uses_rel_const || uses_dyn_int || need_clip_ubo) {
            ubo_var_ = mod_.add_ubo(0u, ps_.is_ps ? 1u : 0u, 256u);
        }

        if (!ps_.is_ps) {
            for (uint32_t r = 0; r < 16u; ++r) {
                if (ps_.out_decls[r].declared && ps_.out_decls[r].usage == USAGE_PSIZE && ps_.out_decls[r].uindex == 0u) {
                    vs_uses_psize_ = true;
                }
                if (ps_.in_decls[r].declared && ps_.in_decls[r].usage == USAGE_PSIZE && ps_.in_decls[r].uindex == 0u) {
                    vs_in_psize_idx_ = static_cast<int32_t>(r);
                    vs_uses_psize_ = true;
                }
            }
            for (const auto &insn : ps_.insns) {
                if (insn_has_dst(insn.op) && !insn.ops.empty() &&
                    insn.ops[0].rtype == REG_RASTOUT && insn.ops[0].rnum == 2u) {
                    vs_uses_psize_ = true;
                    vs_writes_sm2_pts_ = true;
                    break;
                }
            }
        }

        /* Backward oDepth-only DCE when oDepth is stripped */
        const size_t n_insns = ps_.insns.size();
        insn_live_.assign(n_insns, 1u);
        if (ps_.is_ps && disable_depth && ps_.writes_depth) {
            insn_live_.assign(n_insns, 0u);
            std::vector<uint8_t> temp_live(static_cast<size_t>(ps_.max_temp) + 1u, 0u);
            for (size_t idx = n_insns; idx-- > 0;) {
                const auto &in = ps_.insns[idx];
                if (in.op == OP_IF || in.op == OP_IFC || in.op == OP_ELSE || in.op == OP_ENDIF ||
                    in.op == OP_LOOP || in.op == OP_ENDLOOP || in.op == OP_REP || in.op == OP_ENDREP ||
                    in.op == OP_BREAK || in.op == OP_BREAKC || in.op == OP_TEXKILL) {
                    insn_live_[idx] = 1u;
                } else if (insn_has_dst(in.op) && !in.ops.empty() && in.ops[0].rtype == REG_COLOROUT) {
                    insn_live_[idx] = 1u;
                } else if (insn_has_dst(in.op) && !in.ops.empty() && in.ops[0].rtype == REG_DEPTHOUT) {
                    insn_live_[idx] = 0u;
                }
            }
            bool changed = true;
            for (int iter = 0; iter < 64 && changed; ++iter) {
                changed = false;
                for (size_t idx = n_insns; idx-- > 0;) {
                    const auto &in = ps_.insns[idx];
                    if (!insn_live_[idx] && insn_has_dst(in.op) && !in.ops.empty() && in.ops[0].rtype == REG_TEMP) {
                        uint32_t r = in.ops[0].rnum;
                        if (r < temp_live.size() && temp_live[r]) {
                            insn_live_[idx] = 1u;
                            changed = true;
                        }
                    }
                    if (!insn_live_[idx]) continue;
                    size_t sk = insn_has_dst(in.op) ? 1u : 0u;
                    for (size_t k = sk; k < in.ops.size(); ++k) {
                        if (in.ops[k].rtype == REG_TEMP && in.ops[k].rnum < temp_live.size() && !temp_live[in.ops[k].rnum]) {
                            temp_live[in.ops[k].rnum] = 1u;
                            changed = true;
                        }
                    }
                }
            }
        }
        uint32_t eff_samp_mask = 0u;
        for (size_t idx = 0; idx < n_insns; ++idx) {
            if (!insn_live_[idx]) continue;
            const auto &in = ps_.insns[idx];
            if ((in.op == OP_TEXLD || in.op == OP_TEXLDL || in.op == OP_TEXLDD) && in.ops.size() >= 3u) {
                eff_samp_mask |= (1u << (in.ops[2].rnum & 0xFu));
            }
        }
        eff_sampler_mask_ = (ps_.is_ps && disable_depth && ps_.writes_depth) ? eff_samp_mask : ps_.sampler_mask;
        prepass_r32f_and_schlick();

        /* Samplers (Set 1 combined image samplers, or Set 2 SubpassData input attachments) */
        const uint32_t lr_mask = ps_.is_ps ? (opts_.local_read_mask & eff_sampler_mask_) : 0u;
        for (uint32_t s = 0; s < 16u; ++s) {
            if (!(eff_sampler_mask_ & (1u << s))) continue;
            if ((lr_mask >> s) & 1u) {
                subpass_vars_[s] = mod_.add_input_attachment(
                    2u, opts_.local_read_binding[s], true, opts_.local_read_ia_idx[s]);
            } else {
                uint32_t dim = Dim2D;
                if (ps_.samplers[s].stype == SAMP_CUBE) dim = DimCube;
                else if (ps_.samplers[s].stype == SAMP_VOLUME) dim = Dim3D;
                uint32_t bind = ps_.is_ps ? s : (GTA4_VK_VS_SAMP_BIND_BASE + s);
                const bool is_hw_pcf = ps_.is_ps && (dim == Dim2D) && (((opts_.hw_pcf_mask >> s) & 1u) != 0u);
                samp_vars_[s] = mod_.add_sampler(1u, bind, dim, is_hw_pcf);
            }
        }

        if (!ps_.is_ps) {
            if (!setup_vs_io()) { err = "vs io setup failed"; return false; }
        } else {
            if (!setup_ps_io(out_emitted_depth)) { err = "ps io setup failed"; return false; }
        }

        /* Emit shader body */
        if (!emit_body(err)) return false;

        /* Epilog */
        if (!ps_.is_ps) {
            emit_vs_epilog();
        } else {
            emit_ps_epilog(out_emitted_depth);
        }

        out_total_insns = stat_total_;
        out_fp16_insns  = stat_fp16_;
        mod_.finalize(ps_.is_ps ? EM_Fragment : EM_Vertex, out_words);
        return true;
    }

    uint32_t effective_sampler_mask() const { return eff_sampler_mask_; }
    bool     uses_psize() const { return vs_uses_psize_; }

private:
    struct CfEntry {
        bool     is_loop   = false;
        uint32_t merge_lbl = 0;
        uint32_t cont_lbl  = 0;
        uint32_t else_lbl  = 0;
        bool     has_else  = false;
        uint32_t iter_var  = 0;
        uint32_t step_val  = 0;
        bool     is_rep    = false;
    };

    const ParsedShader          &ps_;
    const gta4_vk_spv_options_t &opts_;
    SpvModule                    mod_;
    Fp16Analysis                 fp16_;

    uint32_t ubo_vec4s_ = 1u;
    uint32_t ubo_var_   = 0u;
    uint32_t eff_sampler_mask_ = 0u;
    std::vector<uint8_t> insn_live_;
    std::array<uint32_t, 16> samp_vars_{};
    std::array<uint32_t, 16> subpass_vars_{};

    /* VS I/O & locals */
    std::array<uint32_t, 16> vs_in_vars_{};
    std::array<uint32_t, 16> vs_in_local_{};
    std::array<uint32_t, 16> vs_out_vars_{};
    std::array<uint32_t, 16> vs_out_local_{};
    uint32_t vs_out_pos_ = 0u, vs_out_psize_ = 0u, vs_out_clip_ = 0u;
    uint32_t vs_l_pos_ = 0u, vs_l_fog_ = 0u, vs_l_pts_ = 0u, vs_l_d0_ = 0u, vs_l_d1_ = 0u;
    int32_t  vs_in_psize_idx_ = -1;
    bool     vs_uses_psize_ = false;
    bool     vs_writes_sm2_pts_ = false;
    uint32_t a0_var_ = 0u, aL_var_ = 0u;

    /* PS I/O & locals */
    std::array<uint32_t, 16> ps_in_vars_{};
    std::array<uint32_t, 8>  ps_t_vars_{};
    std::array<uint32_t, 4>  ps_out_vars_{};
    std::array<uint32_t, 4>  ps_l_c_{};
    uint32_t ps_fragcoord_var_   = 0u;
    uint32_t ps_frontfacing_var_ = 0u;
    uint32_t ps_pointcoord_var_  = 0u;
    uint32_t ps_out_depth_var_   = 0u;
    uint32_t ps_l_depth_         = 0u;

    /* R32F Vogel shadow + Schlick Fresnel tracking */
    struct R32fTexInfo {
        bool     active    = false;
        uint8_t  samp_idx  = 0;
        uint8_t  tap_start = 0;
        uint8_t  tap_count = 0;
        uint8_t  total_n   = 4;
        uint32_t samp_id   = 0;
        uint32_t uv_var    = 0;
        uint32_t inv_var   = 0;
        uint32_t z0_var    = 0;
    };
    struct RegShadowTrack {
        uint8_t  kind  = 0; /* 0 = none, 1 = linear R32F shadow depth */
        int8_t   sign  = 1;
        uint16_t tex_i = 0;
    };
    std::vector<R32fTexInfo> r32f_tex_;
    std::vector<RegShadowTrack> reg_shadow_; /* [reg * 4 + lane] */
    std::vector<uint32_t> schlick_dp3_var_;     /* keyed by insn idx */
    std::vector<uint32_t> schlick_tex_dp3_var_; /* keyed by texld insn idx */

    void prepass_r32f_and_schlick() {
        const size_t n = ps_.insns.size();
        r32f_tex_.assign(n, R32fTexInfo{});
        schlick_dp3_var_.assign(n, 0u);
        schlick_tex_dp3_var_.assign(n, 0u);
        if (!ps_.is_ps) return;

        const uint32_t r32f_mask = opts_.r32f_shadow_samp_mask & eff_sampler_mask_ & ~opts_.hw_pcf_mask;
        if (r32f_mask != 0u && opts_.r32f_vogel_taps > 0u) {
            const uint8_t total_n = (opts_.r32f_vogel_taps >= 8u) ? 8u : 4u;
            uint32_t cnt_per_s[16]{};
            for (size_t idx = 0; idx < n; ++idx) {
                if (idx < insn_live_.size() && !insn_live_[idx]) continue;
                const auto &in = ps_.insns[idx];
                if ((in.op == OP_TEXLD || in.op == OP_TEXLDL || in.op == OP_TEXLDD) && in.ops.size() >= 3u) {
                    const uint32_t s = in.ops[2].rnum & 0xFu;
                    if (((r32f_mask >> s) & 1u) != 0u &&
                        ps_.samplers[s].stype != SAMP_CUBE && ps_.samplers[s].stype != SAMP_VOLUME) {
                        cnt_per_s[s]++;
                    }
                }
            }
            uint32_t ord_per_s[16]{};
            for (size_t idx = 0; idx < n; ++idx) {
                if (idx < insn_live_.size() && !insn_live_[idx]) continue;
                const auto &in = ps_.insns[idx];
                if ((in.op == OP_TEXLD || in.op == OP_TEXLDL || in.op == OP_TEXLDD) && in.ops.size() >= 3u) {
                    const uint32_t s = in.ops[2].rnum & 0xFu;
                    if (((r32f_mask >> s) & 1u) != 0u && cnt_per_s[s] > 0u &&
                        ps_.samplers[s].stype != SAMP_CUBE && ps_.samplers[s].stype != SAMP_VOLUME) {
                        const uint32_t k = cnt_per_s[s];
                        const uint32_t o = ord_per_s[s]++;
                        R32fTexInfo info{};
                        info.active    = true;
                        info.samp_idx  = static_cast<uint8_t>(s);
                        info.total_n   = total_n;
                        if (k == 1u) {
                            info.tap_start = 0u;
                            info.tap_count = total_n;
                        } else {
                            uint8_t per = static_cast<uint8_t>(std::max<uint32_t>(1u, total_n / k));
                            info.tap_start = static_cast<uint8_t>((o * per) % total_n);
                            info.tap_count = per;
                        }
                        info.uv_var  = mod_.add_func_var(mod_.t_v2f32_, mod_.const_v2f32(0.0f, 0.0f));
                        info.inv_var = mod_.add_func_var(mod_.t_v2f32_, mod_.const_v2f32(0.0f, 0.0f));
                        info.z0_var  = mod_.add_func_var(mod_.t_f32_, mod_.const_f32(1.0f));
                        r32f_tex_[idx] = info;
                    }
                }
            }
        }

        if (opts_.enable_schlick_fresnel != 0u && opts_.schlick_refl_samp_mask != 0u) {
            const uint32_t sch_m = opts_.schlick_refl_samp_mask & eff_sampler_mask_;
            for (size_t idx = 0; idx < n; ++idx) {
                if (idx < insn_live_.size() && !insn_live_[idx]) continue;
                const auto &in = ps_.insns[idx];
                if ((in.op == OP_TEXLD || in.op == OP_TEXLDL || in.op == OP_TEXLDD) && in.ops.size() >= 3u) {
                    const uint32_t s = in.ops[2].rnum & 0xFu;
                    if (((sch_m >> s) & 1u) == 0u) continue;
                    std::vector<uint8_t> need_r(static_cast<size_t>(ps_.max_temp) + 2u, 0u);
                    if (in.ops[1].rtype == REG_TEMP && in.ops[1].rnum < need_r.size()) {
                        need_r[in.ops[1].rnum] = 1u;
                    }
                    ssize_t found_dp3 = -1;
                    for (size_t j = idx; j-- > 0;) {
                        if (j < insn_live_.size() && !insn_live_[j]) continue;
                        const auto &pj = ps_.insns[j];
                        if (pj.op == OP_DP3 && pj.ops.size() >= 3u &&
                            pj.ops[1].token != pj.ops[2].token &&
                            (pj.ops[1].rtype != pj.ops[2].rtype || pj.ops[1].rnum != pj.ops[2].rnum ||
                             decode_swizzle(pj.ops[1].token) != decode_swizzle(pj.ops[2].token))) {
                            if (pj.ops[0].rtype == REG_TEMP && pj.ops[0].rnum < need_r.size() && need_r[pj.ops[0].rnum]) {
                                found_dp3 = static_cast<ssize_t>(j);
                                break;
                            }
                            if (found_dp3 < 0 && (idx - j) <= 24u) {
                                found_dp3 = static_cast<ssize_t>(j);
                            }
                        }
                        if (insn_has_dst(pj.op) && !pj.ops.empty() && pj.ops[0].rtype == REG_TEMP &&
                            pj.ops[0].rnum < need_r.size() && need_r[pj.ops[0].rnum]) {
                            size_t sk = 1u;
                            for (size_t k = sk; k < pj.ops.size(); ++k) {
                                if (pj.ops[k].rtype == REG_TEMP && pj.ops[k].rnum < need_r.size()) {
                                    need_r[pj.ops[k].rnum] = 1u;
                                }
                            }
                        }
                    }
                    if (found_dp3 >= 0) {
                        uint32_t dvar = schlick_dp3_var_[static_cast<size_t>(found_dp3)];
                        if (!dvar) {
                            dvar = mod_.add_func_var(mod_.t_f32_, mod_.const_f32(1.0f));
                            schlick_dp3_var_[static_cast<size_t>(found_dp3)] = dvar;
                        }
                        schlick_tex_dp3_var_[idx] = dvar;
                    }
                }
            }
        }
    }

    static bool track_reg_slot(const Operand &op, uint32_t *out_base) {
        if (op.rtype == REG_TEMP && op.rnum < 64u) { *out_base = op.rnum * 4u; return true; }
        return false;
    }

    void clear_shadow_dst(const Operand &dst) {
        uint32_t base = 0u;
        if (!track_reg_slot(dst, &base) || base + 4u > reg_shadow_.size()) return;
        const uint32_t wm = decode_wmask(dst.token);
        for (uint32_t l = 0u; l < 4u; ++l) {
            if ((wm >> l) & 1u) reg_shadow_[base + l] = RegShadowTrack{};
        }
    }

    RegShadowTrack read_shadow_lane(const Operand &op, uint32_t lane) const {
        uint32_t base = 0u;
        if (!track_reg_slot(op, &base) || base + 4u > reg_shadow_.size()) return RegShadowTrack{};
        uint32_t smod = decode_src_mod(op.token);
        if (smod != SMOD_NONE && smod != SMOD_NEG) return RegShadowTrack{};
        uint32_t sc = (decode_swizzle(op.token) >> (lane * 2u)) & 3u;
        RegShadowTrack tk = reg_shadow_[base + sc];
        if (tk.kind != 0u && smod == SMOD_NEG) tk.sign = static_cast<int8_t>(-tk.sign);
        return tk;
    }

    uint32_t emit_vogel_cov(const R32fTexInfo &ti, uint32_t other_term, int8_t shadow_sgn, bool is_less_zero) {
        /* Strictly FP32 IGN temporally-rotated Vogel disk PCF; NEVER OpImageSampleDref! */
        uint32_t fc = ps_fragcoord_var_
            ? mod_.load_var(mod_.t_v4f32_, ps_fragcoord_var_)
            : mod_.const_v4f32_splat(0.5f);
        uint32_t fxy = mod_.shuffle(mod_.t_v2f32_, fc, fc, {0u, 1u});
        uint32_t frame_bits = mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_,
                                         mod_.load_pc(6u, mod_.t_u32_), mod_.const_u32(24u));
        uint32_t frame_m = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_, frame_bits, mod_.const_u32(63u));
        uint32_t frame_f = mod_.alloc_id();
        emit_inst(mod_.sec_body_, SpvOpConvertUToF, {mod_.t_f32_, frame_f, frame_m});
        uint32_t tf = mod_.binop(SpvOpFMul, mod_.t_f32_, frame_f, mod_.const_f32(5.588238f));
        uint32_t fxy_t = mod_.binop(SpvOpFAdd, mod_.t_v2f32_, fxy, mod_.make_v2(tf, tf));
        uint32_t ign_k = mod_.const_v2f32(0.06711056f, 0.00583715f);
        uint32_t dt = mod_.binop(SpvOpDot, mod_.t_f32_, fxy_t, ign_k);
        uint32_t fd = mod_.ext(GLSL_Fract, mod_.t_f32_, {dt});
        uint32_t ign = mod_.ext(GLSL_Fract, mod_.t_f32_, {mod_.binop(SpvOpFMul, mod_.t_f32_, fd, mod_.const_f32(52.9829189f))});
        uint32_t theta = mod_.binop(SpvOpFMul, mod_.t_f32_, ign, mod_.const_f32(6.2831853f));
        uint32_t cs = mod_.ext(GLSL_Cos, mod_.t_f32_, {theta});
        uint32_t sn = mod_.ext(GLSL_Sin, mod_.t_f32_, {theta});

        uint32_t uv0 = mod_.load_var(mod_.t_v2f32_, ti.uv_var);
        uint32_t inv_sz = mod_.load_var(mod_.t_v2f32_, ti.inv_var);
        const float rad = (opts_.r32f_vogel_radius > 0.05f) ? opts_.r32f_vogel_radius : 1.5f;
        const float bias = opts_.r32f_shadow_bias;
        const uint8_t cnt = std::max<uint8_t>(1u, ti.tap_count);
        const float inv_cnt = 1.0f / static_cast<float>(cnt);

        uint32_t sum = 0u;
        for (uint8_t k = 0u; k < cnt; ++k) {
            const uint32_t gi = static_cast<uint32_t>(ti.tap_start + k);
            const float rk = std::sqrt((static_cast<float>(gi) + 0.5f) / static_cast<float>(ti.total_n)) * rad;
            const float ak = static_cast<float>(gi) * 2.39996323f;
            const float dx = rk * std::cos(ak);
            const float dy = rk * std::sin(ak);
            uint32_t rx = mod_.binop(SpvOpFSub, mod_.t_f32_,
                                     mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.const_f32(dx), cs),
                                     mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.const_f32(dy), sn));
            uint32_t ry = mod_.binop(SpvOpFAdd, mod_.t_f32_,
                                     mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.const_f32(dx), sn),
                                     mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.const_f32(dy), cs));
            uint32_t off = mod_.binop(SpvOpFMul, mod_.t_v2f32_, mod_.make_v2(rx, ry), inv_sz);
            uint32_t tuv = mod_.binop(SpvOpFAdd, mod_.t_v2f32_, uv0, off);
            uint32_t tap4 = mod_.alloc_id();
            emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod,
                      {mod_.t_v4f32_, tap4, ti.samp_id, tuv, ImgOpLod, mod_.const_f32(0.0f)});
            uint32_t tz = mod_.extract(mod_.t_f32_, tap4, 0u);
            const float tap_bias = bias * (0.5f + 0.5f * (rk / rad));
            if (tap_bias != 0.0f) tz = mod_.binop(SpvOpFAdd, mod_.t_f32_, tz, mod_.const_f32(tap_bias));
            uint32_t cond_t = (shadow_sgn >= 0)
                ? mod_.binop(SpvOpFAdd, mod_.t_f32_, other_term, tz)
                : mod_.binop(SpvOpFSub, mod_.t_f32_, other_term, tz);
            uint32_t pass = mod_.binop(is_less_zero ? SpvOpFOrdLessThan : SpvOpFOrdGreaterThanEqual,
                                       mod_.t_bool_, cond_t, mod_.const_f32(0.0f));
            uint32_t tv = mod_.select_val(mod_.t_f32_, pass, mod_.const_f32(1.0f), mod_.const_f32(0.0f));
            sum = (sum == 0u) ? tv : mod_.binop(SpvOpFAdd, mod_.t_f32_, sum, tv);
        }
        return (cnt > 1u) ? mod_.binop(SpvOpFMul, mod_.t_f32_, sum, mod_.const_f32(inv_cnt)) : sum;
    }

    std::vector<uint32_t> r_vars_;
    std::vector<uint32_t> hr_vars_;
    std::vector<CfEntry>  cf_stack_;
    uint32_t stat_total_ = 0u;
    uint32_t stat_fp16_  = 0u;

    bool is_ps_reg_allowed(uint32_t rtype, uint32_t rnum) const {
        if (!ps_.is_ps) return true;
        if (ps_.major >= 3u) {
            if (rtype == REG_INPUT && rnum < 16u && ps_.in_decls[rnum].declared) {
                uint32_t loc = 0u;
                if (semantic_to_user_loc(ps_.in_decls[rnum].usage, ps_.in_decls[rnum].uindex, &loc)) {
                    return ((opts_.ps_allowed_loc_mask >> loc) & 1u) != 0u;
                }
            }
            return false;
        }
        if (rtype == REG_INPUT && rnum < 2u) return ((opts_.ps_allowed_loc_mask >> rnum) & 1u) != 0u;
        if (rtype == REG_ADDR_TEX && rnum < 8u) return ((opts_.ps_allowed_loc_mask >> (kLocTexcoordBase + rnum)) & 1u) != 0u;
        return false;
    }

    bool is_ps_input_fp16(uint32_t rnum) const {
        if (opts_.disable_fp16) return false;
        if (ps_.major >= 3u) {
            if (rnum < 16u && ps_.in_decls[rnum].declared) {
                uint32_t loc = 0u;
                if (semantic_to_user_loc(ps_.in_decls[rnum].usage, ps_.in_decls[rnum].uindex, &loc)) {
                    return loc <= 1u;
                }
            }
            return false;
        }
        return rnum < 2u;
    }

    bool setup_vs_io() {
        const uint32_t z4 = mod_.const_v4f32_splat(0.0f);
        const uint32_t o_f = mod_.const_f32(1.0f);

        for (uint32_t i = 0; i < 16u; ++i) {
            if (!(ps_.input_mask & (1u << i))) continue;
            uint32_t vin = mod_.add_global_var(SC_Input, mod_.t_v4f32_);
            mod_.decorate(vin, DecLocation, i);
            vs_in_vars_[i] = vin;
            vs_in_local_[i] = mod_.add_func_var(mod_.t_v4f32_);

            /* Load input and apply DEC3N .w = 1.0 fixup */
            uint32_t v = mod_.load_var(mod_.t_v4f32_, vin);
            if ((opts_.vs_decl_dec3n_mask >> i) & 1u) {
                v = mod_.make_v4(mod_.extract(mod_.t_f32_, v, 0),
                                 mod_.extract(mod_.t_f32_, v, 1),
                                 mod_.extract(mod_.t_f32_, v, 2),
                                 o_f);
            } else {
                uint32_t dmask = mod_.load_pc(2u, mod_.t_u32_);
                uint32_t sh = mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, dmask, mod_.const_u32(i));
                uint32_t bit = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_, sh, mod_.const_u32(1u));
                uint32_t cond = mod_.binop(SpvOpINotEqual, mod_.t_bool_, bit, mod_.const_u32(0u));
                uint32_t orig_w = mod_.extract(mod_.t_f32_, v, 3);
                uint32_t new_w = mod_.select_val(mod_.t_f32_, cond, o_f, orig_w);
                v = mod_.make_v4(mod_.extract(mod_.t_f32_, v, 0),
                                 mod_.extract(mod_.t_f32_, v, 1),
                                 mod_.extract(mod_.t_f32_, v, 2),
                                 new_w);
            }
            mod_.store_var(vs_in_local_[i], v);
        }

        /* Position output */
        vs_out_pos_ = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
        mod_.decorate(vs_out_pos_, DecBuiltIn, BuiltInPosition);

        if (opts_.enable_clip_distance != 0) {
            emit_inst(mod_.sec_caps_, SpvOpCapability, {32u}); /* SpvCapabilityClipDistance */
            /* stride = 0u: NO DecArrayStride allowed on SC_Output built-in array */
            vs_out_clip_ = mod_.add_global_var(SC_Output, mod_.arr_type(mod_.t_f32_, 6u, 0u));
            mod_.decorate(vs_out_clip_, DecBuiltIn, BuiltInClipDistance);
        }
        if (vs_uses_psize_ || opts_.emit_point_size != 0) {
            vs_out_psize_ = mod_.add_global_var(SC_Output, mod_.t_f32_);
            mod_.decorate(vs_out_psize_, DecBuiltIn, BuiltInPointSize);
        }

        if (ps_.major >= 3u) {
            for (uint32_t i = 0; i < 16u; ++i) {
                if (ps_.out_decls[i].declared || (ps_.output_mask & (1u << i))) {
                    vs_out_local_[i] = mod_.add_func_var(mod_.t_v4f32_, z4);
                }
                if (!ps_.out_decls[i].declared) continue;
                const uint32_t u = ps_.out_decls[i].usage;
                const uint32_t ui = ps_.out_decls[i].uindex;
                if (u == USAGE_POSITION && ui == 0u) continue;
                if (u == USAGE_PSIZE && ui == 0u) {
                    if (!vs_out_psize_) {
                        vs_out_psize_ = mod_.add_global_var(SC_Output, mod_.t_f32_);
                        mod_.decorate(vs_out_psize_, DecBuiltIn, BuiltInPointSize);
                    }
                    continue;
                }
                uint32_t loc = 0u;
                if (semantic_to_user_loc(u, ui, &loc)) {
                    uint32_t ov = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
                    mod_.decorate(ov, DecLocation, loc);
                    if (loc <= 1u) mod_.relaxed(ov, true); /* Must match PS input */
                    vs_out_vars_[i] = ov;
                }
            }
        } else {
            vs_l_pos_ = mod_.add_func_var(mod_.t_v4f32_, z4);
            vs_l_fog_ = mod_.add_func_var(mod_.t_v4f32_, z4);
            vs_l_pts_ = mod_.add_func_var(mod_.t_v4f32_, mod_.const_v4f32_splat(1.0f));
            vs_l_d0_  = mod_.add_func_var(mod_.t_v4f32_, z4);
            vs_l_d1_  = mod_.add_func_var(mod_.t_v4f32_, z4);
            uint32_t ov0 = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
            mod_.decorate(ov0, DecLocation, 0u); mod_.relaxed(ov0, true);
            vs_out_vars_[14] = ov0;
            uint32_t ov1 = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
            mod_.decorate(ov1, DecLocation, 1u); mod_.relaxed(ov1, true);
            vs_out_vars_[15] = ov1;
            for (uint32_t i = 0; i < 8u; ++i) {
                if (ps_.output_mask & (1u << i)) {
                    vs_out_local_[i] = mod_.add_func_var(mod_.t_v4f32_, z4);
                    uint32_t ov = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
                    mod_.decorate(ov, DecLocation, kLocTexcoordBase + i);
                    vs_out_vars_[i] = ov;
                }
            }
        }

        if (ps_.uses_temp) {
            r_vars_.resize(ps_.max_temp + 1u, 0u);
            for (uint32_t r = 0; r <= ps_.max_temp; ++r) r_vars_[r] = mod_.add_func_var(mod_.t_v4f32_, z4);
        }
        if (ps_.uses_a0) a0_var_ = mod_.add_func_var(mod_.t_v4i32_, mod_.const_v4i32(0, 0, 0, 0));
        if (ps_.uses_aL) aL_var_ = mod_.add_func_var(mod_.t_i32_, mod_.const_i32(0));
        return true;
    }

    bool setup_ps_io(bool emit_depth) {
        const uint32_t z4 = mod_.const_v4f32_splat(0.0f);

        if (ps_.uses_vpos || (opts_.r32f_vogel_taps > 0u && (opts_.r32f_shadow_samp_mask & eff_sampler_mask_ & ~opts_.hw_pcf_mask) != 0u)) {
            ps_fragcoord_var_ = mod_.add_global_var(SC_Input, mod_.t_v4f32_);
            mod_.decorate(ps_fragcoord_var_, DecBuiltIn, BuiltInFragCoord);
        }
        if (ps_.uses_vface) {
            ps_frontfacing_var_ = mod_.add_global_var(SC_Input, mod_.t_bool_);
            mod_.decorate(ps_frontfacing_var_, DecBuiltIn, BuiltInFrontFacing);
        }
        if (opts_.point_sprite_enable != 0) {
            ps_pointcoord_var_ = mod_.add_global_var(SC_Input, mod_.t_v2f32_);
            mod_.decorate(ps_pointcoord_var_, DecBuiltIn, BuiltInPointCoord);
        }

        if (ps_.major >= 3u) {
            for (uint32_t i = 0; i < 16u; ++i) {
                if (!ps_.in_decls[i].declared) continue;
                if (ps_pointcoord_var_ && ps_.in_decls[i].usage == USAGE_TEXCOORD && ps_.in_decls[i].uindex == 0u) {
                    continue;
                }
                uint32_t loc = 0u;
                if (semantic_to_user_loc(ps_.in_decls[i].usage, ps_.in_decls[i].uindex, &loc)) {
                    if (((opts_.ps_allowed_loc_mask >> loc) & 1u) == 0u) continue;
                    uint32_t iv = mod_.add_global_var(SC_Input, mod_.t_v4f32_);
                    mod_.decorate(iv, DecLocation, loc);
                    if (loc <= 1u) mod_.relaxed(iv, true); /* Matches VS output */
                    if (ps_.in_decls[i].centroid) mod_.decorate(iv, DecCentroid);
                    ps_in_vars_[i] = iv;
                }
            }
        } else {
            for (uint32_t i = 0; i < 2u; ++i) {
                if ((ps_.input_mask & (1u << i)) && ((opts_.ps_allowed_loc_mask >> i) & 1u) != 0u) {
                    uint32_t iv = mod_.add_global_var(SC_Input, mod_.t_v4f32_);
                    mod_.decorate(iv, DecLocation, i);
                    mod_.relaxed(iv, true);
                    ps_in_vars_[i] = iv;
                }
            }
            if (!ps_pointcoord_var_) {
                for (uint32_t i = 0; i < 8u; ++i) {
                    uint32_t loc = kLocTexcoordBase + i;
                    if (ps_.in_decls[i].declared && ((opts_.ps_allowed_loc_mask >> loc) & 1u) != 0u) {
                        uint32_t iv = mod_.add_global_var(SC_Input, mod_.t_v4f32_);
                        mod_.decorate(iv, DecLocation, loc);
                        ps_t_vars_[i] = iv;
                    }
                }
            }
        }

        for (uint32_t i = 0; i < 4u; ++i) {
            if (!(ps_.output_mask & (1u << i))) continue;
            bool rt_fp32 = ((opts_.ps_fp32_rt_mask >> i) & 1u) != 0u;
            uint32_t ov = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
            mod_.decorate(ov, DecLocation, i);
            mod_.relaxed(ov, !rt_fp32);
            ps_out_vars_[i] = ov;
            ps_l_c_[i] = mod_.add_func_var(mod_.t_v4f32_, z4, !rt_fp32);
        }

        if (ps_.writes_depth) {
            ps_l_depth_ = mod_.add_func_var(mod_.t_v4f32_, z4);
            if (emit_depth) {
                emit_inst(mod_.sec_mode_, SpvOpExecutionMode, {mod_.id_main_, ExecModeDepthReplacing});
                ps_out_depth_var_ = mod_.add_global_var(SC_Output, mod_.t_f32_);
                mod_.decorate(ps_out_depth_var_, DecBuiltIn, 22u /* FragDepth */);
            }
        }

        if (ps_.uses_temp) {
            uint32_t n = (fp16_.enabled && fp16_.num_temps > 0u) ? fp16_.num_temps : (ps_.max_temp + 1u);
            r_vars_.resize(n, 0u);
            hr_vars_.resize(n, 0u);
            for (uint32_t r = 0; r < n; ++r) {
                if (!fp16_.enabled || fp16_.any_r_temp)  r_vars_[r]  = mod_.add_func_var(mod_.t_v4f32_, z4, false);
                if (fp16_.enabled && fp16_.any_hr_temp)  hr_vars_[r] = mod_.add_func_var(mod_.t_v4f32_, z4, true);
            }
        }
        if (ps_.uses_aL) aL_var_ = mod_.add_func_var(mod_.t_i32_, mod_.const_i32(0));
        return true;
    }

    uint32_t emit_const_read(uint32_t base, const Operand *rel_from) {
        if (rel_from && rel_from->has_rel) {
            const uint32_t rel_rt = decode_reg_type(rel_from->rel_token);
            const uint32_t rel_sw = decode_swizzle(rel_from->rel_token);
            uint32_t idx = 0u;
            if (rel_rt == REG_LOOP && aL_var_) {
                idx = mod_.load_var(mod_.t_i32_, aL_var_);
            } else if (a0_var_) {
                uint32_t a0v = mod_.load_var(mod_.t_v4i32_, a0_var_);
                idx = mod_.extract(mod_.t_i32_, a0v, rel_sw & 0x3u);
            } else {
                idx = mod_.const_i32(0);
            }
            uint32_t full = mod_.binop(SpvOpIAdd, mod_.t_i32_, mod_.const_i32(static_cast<int32_t>(base)), idx);
            uint32_t clamped = mod_.ext(GLSL_SClamp, mod_.t_i32_, {full, mod_.const_i32(0), mod_.const_i32(static_cast<int32_t>(ubo_vec4s_ - 1u))});
            if (!ubo_var_) return mod_.const_v4f32_splat(0.0f);
            uint32_t ptr = mod_.alloc_id();
            emit_inst(mod_.sec_body_, SpvOpAccessChain, {mod_.ptr_type(SC_Uniform, mod_.t_v4f32_), ptr, ubo_var_, mod_.const_i32(0), clamped});
            uint32_t res = mod_.load_var(mod_.t_v4f32_, ptr);
            if (!ps_.def_floats.empty()) {
                /* Overlay inline def c# constants matching metal_shader.cpp */
                uint32_t vvar = mod_.add_func_var(mod_.t_v4f32_);
                mod_.store_var(vvar, res);
                for (const auto &kv : ps_.def_floats) {
                    uint32_t eq = mod_.binop(SpvOpIEqual, mod_.t_bool_, full, mod_.const_i32(static_cast<int32_t>(kv.first)));
                    uint32_t dc = mod_.const_v4f32_bits(kv.second.bits[0], kv.second.bits[1], kv.second.bits[2], kv.second.bits[3]);
                    uint32_t cur = mod_.load_var(mod_.t_v4f32_, vvar);
                    mod_.store_var(vvar, mod_.select_val(mod_.t_v4f32_, eq, dc, cur));
                }
                res = mod_.load_var(mod_.t_v4f32_, vvar);
            }
            return res;
        }
        auto it = ps_.def_floats.find(base);
        if (it != ps_.def_floats.end()) {
            const auto &df = it->second;
            return mod_.const_v4f32_bits(df.bits[0], df.bits[1], df.bits[2], df.bits[3]);
        }
        if (!ubo_var_) return mod_.const_v4f32_splat(0.0f);
        uint32_t cidx = std::min(base, ubo_vec4s_ - 1u);
        uint32_t ptr = mod_.alloc_id();
        emit_inst(mod_.sec_body_, SpvOpAccessChain, {mod_.ptr_type(SC_Uniform, mod_.t_v4f32_), ptr, ubo_var_, mod_.const_i32(0), mod_.const_i32(static_cast<int32_t>(cidx))});
        return mod_.load_var(mod_.t_v4f32_, ptr);
    }

    uint32_t read_temp_vec4(size_t insn_idx, uint32_t rnum, uint32_t swiz, uint32_t needed_lanes, bool want_fp16) {
        if (!fp16_.enabled || rnum >= r_vars_.size()) {
            uint32_t v = (rnum < r_vars_.size() && r_vars_[rnum]) ? mod_.load_var(mod_.t_v4f32_, r_vars_[rnum]) : mod_.const_v4f32_splat(0.0f);
            if (swiz != 0xE4u) v = mod_.shuffle(mod_.t_v4f32_, v, v, {swiz & 3u, (swiz >> 2) & 3u, (swiz >> 4) & 3u, (swiz >> 6) & 3u});
            return v;
        }
        int lstate[4] = {-1, -1, -1, -1};
        bool any32 = false, any16 = false, anyz = false;
        for (uint32_t l = 0; l < 4u; ++l) {
            if (!((needed_lanes >> l) & 1u)) continue;
            uint32_t sc = (swiz >> (l * 2u)) & 3u;
            const RegDefSet *rds = fp16_.find_rdef(insn_idx, rnum, sc);
            if (!rds || rds->defs.empty()) { lstate[l] = 0; anyz = true; }
            else if (fp16_.def_bank[rds->defs[0]][sc] == BANK_FP16) { lstate[l] = 2; any16 = true; }
            else { lstate[l] = 1; any32 = true; }
        }
        if (!any32 && !any16) return mod_.const_v4f32_splat(0.0f);
        if (any16 && !any32 && !anyz) {
            uint32_t v = hr_vars_[rnum] ? mod_.load_var(mod_.t_v4f32_, hr_vars_[rnum], want_fp16) : mod_.const_v4f32_splat(0.0f);
            if (swiz != 0xE4u) v = mod_.shuffle(mod_.t_v4f32_, v, v, {swiz & 3u, (swiz >> 2) & 3u, (swiz >> 4) & 3u, (swiz >> 6) & 3u}, want_fp16);
            return v;
        }
        if (any32 && !any16 && !anyz) {
            uint32_t v = r_vars_[rnum] ? mod_.load_var(mod_.t_v4f32_, r_vars_[rnum], false) : mod_.const_v4f32_splat(0.0f);
            if (swiz != 0xE4u) v = mod_.shuffle(mod_.t_v4f32_, v, v, {swiz & 3u, (swiz >> 2) & 3u, (swiz >> 4) & 3u, (swiz >> 6) & 3u}, false);
            return v;
        }
        uint32_t vr = (any32 && r_vars_[rnum]) ? mod_.load_var(mod_.t_v4f32_, r_vars_[rnum], false) : 0u;
        uint32_t vhr = (any16 && hr_vars_[rnum]) ? mod_.load_var(mod_.t_v4f32_, hr_vars_[rnum], want_fp16) : 0u;
        uint32_t e[4];
        uint32_t zf = mod_.const_f32(0.0f);
        for (uint32_t l = 0; l < 4u; ++l) {
            uint32_t sc = (swiz >> (l * 2u)) & 3u;
            if (lstate[l] == 2 && vhr) e[l] = mod_.extract(mod_.t_f32_, vhr, sc, want_fp16);
            else if (lstate[l] == 1 && vr) e[l] = mod_.extract(mod_.t_f32_, vr, sc, false);
            else e[l] = zf;
        }
        return mod_.make_v4(e[0], e[1], e[2], e[3], want_fp16);
    }

    uint32_t apply_smod(uint32_t v, uint32_t smod, bool fp16) {
        if (smod == SMOD_NONE) return v;
        const uint32_t c05 = mod_.const_v4f32_splat(0.5f);
        const uint32_t c10 = mod_.const_v4f32_splat(1.0f);
        const uint32_t c20 = mod_.const_v4f32_splat(2.0f);
        switch (smod) {
            case SMOD_NEG:     return mod_.unop(SpvOpFNegate, mod_.t_v4f32_, v, fp16);
            case SMOD_BIAS:    return mod_.binop(SpvOpFSub, mod_.t_v4f32_, v, c05, fp16);
            case SMOD_BIASNEG: return mod_.unop(SpvOpFNegate, mod_.t_v4f32_, mod_.binop(SpvOpFSub, mod_.t_v4f32_, v, c05, fp16), fp16);
            case SMOD_SIGN:    return mod_.binop(SpvOpFMul, mod_.t_v4f32_, mod_.binop(SpvOpFSub, mod_.t_v4f32_, v, c05, fp16), c20, fp16);
            case SMOD_SIGNNEG: return mod_.unop(SpvOpFNegate, mod_.t_v4f32_, mod_.binop(SpvOpFMul, mod_.t_v4f32_, mod_.binop(SpvOpFSub, mod_.t_v4f32_, v, c05, fp16), c20, fp16), fp16);
            case SMOD_COMP:
            case SMOD_NOT:     return mod_.binop(SpvOpFSub, mod_.t_v4f32_, c10, v, fp16);
            case SMOD_X2:      return mod_.binop(SpvOpFMul, mod_.t_v4f32_, v, c20, fp16);
            case SMOD_X2NEG:   return mod_.unop(SpvOpFNegate, mod_.t_v4f32_, mod_.binop(SpvOpFMul, mod_.t_v4f32_, v, c20, fp16), fp16);
            case SMOD_DZ:      return mod_.binop(SpvOpFDiv, mod_.t_v4f32_, v, mod_.splat_v4(mod_.extract(mod_.t_f32_, v, 2, fp16), fp16), fp16);
            case SMOD_DW:      return mod_.binop(SpvOpFDiv, mod_.t_v4f32_, v, mod_.splat_v4(mod_.extract(mod_.t_f32_, v, 3, fp16), fp16), fp16);
            case SMOD_ABS:     return mod_.ext(GLSL_FAbs, mod_.t_v4f32_, {v}, fp16);
            case SMOD_ABSNEG:  return mod_.unop(SpvOpFNegate, mod_.t_v4f32_, mod_.ext(GLSL_FAbs, mod_.t_v4f32_, {v}, fp16), fp16);
            default:           return v;
        }
    }

    uint32_t read_src(size_t insn_idx, const Operand &opr, uint32_t needed_lanes, bool want_fp16) {
        const uint32_t swiz = decode_swizzle(opr.token);
        const uint32_t smod = decode_src_mod(opr.token);
        uint32_t v = 0u;
        bool val_fp16 = false;

        if (opr.rtype == REG_TEMP) {
            v = read_temp_vec4(insn_idx, opr.rnum, swiz, needed_lanes, want_fp16);
            return apply_smod(v, smod, want_fp16);
        }

        switch (opr.rtype) {
            case REG_INPUT:
                if (!ps_.is_ps) {
                    v = (opr.rnum < 16u && vs_in_local_[opr.rnum]) ? mod_.load_var(mod_.t_v4f32_, vs_in_local_[opr.rnum]) : mod_.const_v4f32(0, 0, 0, 1);
                } else if (ps_pointcoord_var_ && ps_.major >= 3u && opr.rnum < 16u &&
                           ps_.in_decls[opr.rnum].declared &&
                           ps_.in_decls[opr.rnum].usage == USAGE_TEXCOORD &&
                           ps_.in_decls[opr.rnum].uindex == 0u) {
                    uint32_t pc2 = mod_.load_var(mod_.t_v2f32_, ps_pointcoord_var_);
                    v = mod_.make_v4(mod_.extract(mod_.t_f32_, pc2, 0u), mod_.extract(mod_.t_f32_, pc2, 1u),
                                     mod_.const_f32(0.0f), mod_.const_f32(1.0f));
                } else if (!is_ps_reg_allowed(REG_INPUT, opr.rnum) || opr.rnum >= 16u || !ps_in_vars_[opr.rnum]) {
                    v = mod_.const_v4f32(0, 0, 0, 1);
                } else {
                    val_fp16 = is_ps_input_fp16(opr.rnum);
                    v = mod_.load_var(mod_.t_v4f32_, ps_in_vars_[opr.rnum], val_fp16);
                }
                break;
            case REG_CONST:
                v = emit_const_read(opr.rnum, &opr);
                break;
            case REG_ADDR_TEX:
                if (!ps_.is_ps) {
                    v = a0_var_ ? mod_.unop(SpvOpConvertSToF, mod_.t_v4f32_, mod_.load_var(mod_.t_v4i32_, a0_var_)) : mod_.const_v4f32_splat(0.0f);
                } else if (ps_pointcoord_var_ && ps_.major < 3u && opr.rnum < 8u) {
                    uint32_t pc2 = mod_.load_var(mod_.t_v2f32_, ps_pointcoord_var_);
                    v = mod_.make_v4(mod_.extract(mod_.t_f32_, pc2, 0u), mod_.extract(mod_.t_f32_, pc2, 1u),
                                     mod_.const_f32(0.0f), mod_.const_f32(1.0f));
                } else if (!is_ps_reg_allowed(REG_ADDR_TEX, opr.rnum) || opr.rnum >= 8u || !ps_t_vars_[opr.rnum]) {
                    v = mod_.const_v4f32(0, 0, 0, 1);
                } else {
                    v = mod_.load_var(mod_.t_v4f32_, ps_t_vars_[opr.rnum]);
                }
                break;
            case REG_RASTOUT:
                if (opr.rnum == 0u && vs_l_pos_) v = mod_.load_var(mod_.t_v4f32_, vs_l_pos_);
                else if (opr.rnum == 1u && vs_l_fog_) v = mod_.load_var(mod_.t_v4f32_, vs_l_fog_);
                else if (vs_l_pts_) v = mod_.load_var(mod_.t_v4f32_, vs_l_pts_);
                else v = mod_.const_v4f32_splat(0.0f);
                break;
            case REG_ATTROUT:
                v = (opr.rnum == 0u && vs_l_d0_) ? mod_.load_var(mod_.t_v4f32_, vs_l_d0_)
                  : (opr.rnum == 1u && vs_l_d1_) ? mod_.load_var(mod_.t_v4f32_, vs_l_d1_)
                  : mod_.const_v4f32_splat(0.0f);
                break;
            case REG_OUTPUT:
                v = (opr.rnum < 16u && vs_out_local_[opr.rnum]) ? mod_.load_var(mod_.t_v4f32_, vs_out_local_[opr.rnum]) : mod_.const_v4f32_splat(0.0f);
                break;
            case REG_COLOROUT:
                if (opr.rnum < 4u && ps_l_c_[opr.rnum]) {
                    val_fp16 = !opts_.disable_fp16 && (((opts_.ps_fp32_rt_mask >> opr.rnum) & 1u) == 0u);
                    v = mod_.load_var(mod_.t_v4f32_, ps_l_c_[opr.rnum], val_fp16);
                } else {
                    v = mod_.const_v4f32_splat(0.0f);
                }
                break;
            case REG_DEPTHOUT:
                v = ps_l_depth_ ? mod_.load_var(mod_.t_v4f32_, ps_l_depth_) : mod_.const_v4f32_splat(0.0f);
                break;
            case REG_MISCTYPE:
                if (opr.rnum == 0u && ps_fragcoord_var_) {
                    uint32_t fc = mod_.load_var(mod_.t_v4f32_, ps_fragcoord_var_);
                    uint32_t xy = mod_.shuffle(mod_.t_v2f32_, fc, fc, {0u, 1u});
                    uint32_t sc = mod_.load_pc(8u, mod_.t_v2f32_);
                    uint32_t fl = mod_.ext(GLSL_Floor, mod_.t_v2f32_, {mod_.binop(SpvOpFMul, mod_.t_v2f32_, xy, sc)});
                    v = mod_.make_v4(mod_.extract(mod_.t_f32_, fl, 0), mod_.extract(mod_.t_f32_, fl, 1),
                                     mod_.const_f32(0.0f), mod_.const_f32(1.0f));
                } else if (opr.rnum == 1u && ps_frontfacing_var_) {
                    uint32_t ff = mod_.load_var(mod_.t_bool_, ps_frontfacing_var_);
                    uint32_t sg = mod_.select_val(mod_.t_f32_, ff, mod_.const_f32(1.0f), mod_.const_f32(-1.0f));
                    v = mod_.splat_v4(sg);
                } else {
                    v = mod_.const_v4f32_splat(0.0f);
                }
                break;
            default:
                v = mod_.const_v4f32_splat(0.0f);
                break;
        }
        if (swiz != 0xE4u) {
            v = mod_.shuffle(mod_.t_v4f32_, v, v, {swiz & 3u, (swiz >> 2) & 3u, (swiz >> 4) & 3u, (swiz >> 6) & 3u}, val_fp16 && want_fp16);
        }
        return apply_smod(v, smod, want_fp16);
    }

    uint32_t resolve_dst_var(const Operand &dst, bool *out_fp16 = nullptr) const {
        if (out_fp16) *out_fp16 = false;
        switch (dst.rtype) {
            case REG_TEMP:     return (dst.rnum < r_vars_.size()) ? r_vars_[dst.rnum] : 0u;
            case REG_RASTOUT:  return (dst.rnum == 0u) ? vs_l_pos_ : (dst.rnum == 1u) ? vs_l_fog_ : vs_l_pts_;
            case REG_ATTROUT:  return (dst.rnum == 0u) ? vs_l_d0_ : (dst.rnum == 1u) ? vs_l_d1_ : 0u;
            case REG_OUTPUT:   return (dst.rnum < 16u) ? vs_out_local_[dst.rnum] : 0u;
            case REG_COLOROUT:
                if (dst.rnum < 4u && ps_l_c_[dst.rnum]) {
                    if (out_fp16) *out_fp16 = !opts_.disable_fp16 && (((opts_.ps_fp32_rt_mask >> dst.rnum) & 1u) == 0u);
                    return ps_l_c_[dst.rnum];
                }
                return 0u;
            case REG_DEPTHOUT: return ps_l_depth_;
            default:           return 0u;
        }
    }

    void store_masked(uint32_t var, uint32_t wmask, uint32_t rhs, bool fp16) {
        if (!var || wmask == 0u) return;
        if (wmask == 0xFu) {
            mod_.store_var(var, rhs);
            return;
        }
        uint32_t old = mod_.load_var(mod_.t_v4f32_, var, fp16);
        uint32_t m0 = (wmask & 1u) ? 4u : 0u;
        uint32_t m1 = (wmask & 2u) ? 5u : 1u;
        uint32_t m2 = (wmask & 4u) ? 6u : 2u;
        uint32_t m3 = (wmask & 8u) ? 7u : 3u;
        uint32_t merged = mod_.shuffle(mod_.t_v4f32_, old, rhs, {m0, m1, m2, m3}, fp16);
        mod_.store_var(var, merged);
    }

    void write_dst(size_t insn_idx, const Operand &dst, uint32_t rhs, bool rhs_fp16) {
        const uint32_t wmask = decode_wmask(dst.token);
        if (wmask == 0u) return;
        const uint32_t shift = decode_dst_shift(dst.token);
        float scale = 1.0f;
        if      (shift == 1u)  scale = 2.0f;
        else if (shift == 2u)  scale = 4.0f;
        else if (shift == 3u)  scale = 8.0f;
        else if (shift == 15u) scale = 0.5f;
        else if (shift == 14u) scale = 0.25f;
        else if (shift == 13u) scale = 0.125f;
        if (scale != 1.0f) rhs = mod_.binop(SpvOpVectorTimesScalar, mod_.t_v4f32_, rhs, mod_.const_f32(scale), rhs_fp16);
        if (decode_dst_mod(dst.token) & 0x1u) {
            rhs = mod_.ext(GLSL_NClamp, mod_.t_v4f32_, {rhs, mod_.const_v4f32_splat(0.0f), mod_.const_v4f32_splat(1.0f)}, rhs_fp16);
        }

        if (ps_.is_ps && fp16_.enabled && dst.rtype == REG_TEMP && !dst.has_rel && dst.rnum < r_vars_.size()) {
            uint32_t rm = 0u, hrm = 0u;
            for (uint32_t c = 0; c < 4u; ++c) {
                if (!((wmask >> c) & 1u)) continue;
                if (fp16_.def_bank[insn_idx][c] == BANK_FP16) hrm |= (1u << c);
                else rm |= (1u << c);
            }
            if (rm && r_vars_[dst.rnum])  store_masked(r_vars_[dst.rnum], rm, rhs, false);
            if (hrm && hr_vars_[dst.rnum]) store_masked(hr_vars_[dst.rnum], hrm, rhs, true);
            return;
        }
        bool dst_fp16 = false;
        uint32_t var = resolve_dst_var(dst, &dst_fp16);
        store_masked(var, wmask, rhs, dst_fp16);
    }

    uint32_t read_bool_const(uint32_t idx) {
        auto it = ps_.def_bools.find(idx);
        if (it != ps_.def_bools.end()) return mod_.const_bool(it->second.val);
        uint32_t bm = mod_.load_pc(ps_.is_ps ? 5u : 1u, mod_.t_u32_);
        uint32_t sh = mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, bm, mod_.const_u32(idx & 0x1Fu));
        uint32_t b  = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_, sh, mod_.const_u32(1u));
        return mod_.binop(SpvOpINotEqual, mod_.t_bool_, b, mod_.const_u32(0u));
    }

    uint32_t read_int_const_x(uint32_t idx, uint32_t *out_y = nullptr, uint32_t *out_z = nullptr) {
        auto it = ps_.def_ints.find(idx);
        if (it != ps_.def_ints.end()) {
            if (out_y) *out_y = mod_.const_i32(it->second.vals[1]);
            if (out_z) *out_z = mod_.const_i32(it->second.vals[2]);
            return mod_.const_i32(it->second.vals[0]);
        }
        if (ubo_var_ != 0u) {
            uint32_t ptr = mod_.alloc_id();
            emit_inst(mod_.sec_body_, SpvOpAccessChain, {
                mod_.ptr_type(SC_Uniform, mod_.t_v4i32_),
                ptr,
                ubo_var_,
                mod_.const_i32(1),
                mod_.const_i32(static_cast<int32_t>(idx & 0xFu))
            });
            uint32_t v = mod_.load_var(mod_.t_v4i32_, ptr);
            if (out_y) *out_y = mod_.extract(mod_.t_i32_, v, 1u);
            if (out_z) *out_z = mod_.extract(mod_.t_i32_, v, 2u);
            return mod_.extract(mod_.t_i32_, v, 0u);
        }
        if (out_y) *out_y = mod_.const_i32(0);
        if (out_z) *out_z = mod_.const_i32(1);
        return mod_.const_i32(0);
    }

    uint32_t emit_cmp_scalar(uint32_t spec, uint32_t a, uint32_t b) {
        switch (spec & 7u) {
            case 1u: return mod_.binop(SpvOpFOrdGreaterThan, mod_.t_bool_, a, b);
            case 2u: return mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, a, b);
            case 3u: return mod_.binop(SpvOpFOrdGreaterThanEqual, mod_.t_bool_, a, b);
            case 4u: return mod_.binop(SpvOpFOrdLessThan, mod_.t_bool_, a, b);
            case 5u: return mod_.binop(SpvOpFOrdNotEqual, mod_.t_bool_, a, b);
            case 6u: return mod_.binop(SpvOpFOrdLessThanEqual, mod_.t_bool_, a, b);
            default: return mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, a, b);
        }
    }

    void emit_tex_sample(size_t i, const Instruction &insn) {
        const Operand &dst   = insn.ops[0];
        const Operand &coord = insn.ops[1];
        const Operand &samp  = insn.ops[2];
        const uint32_t s_idx = samp.rnum & 0xFu;
        const uint32_t stype = ps_.samplers[s_idx].stype;

        if (ps_.is_ps && subpass_vars_[s_idx]) {
            const bool is_depth_ia = ((opts_.local_read_depth_mask >> s_idx) & 1u) != 0u;
            const bool is_r16f_ia  = ((opts_.local_read_r16f_mask >> s_idx) & 1u) != 0u;
            const bool tex_res_fp16 = !is_depth_ia && fp16_.enabled && !opts_.disable_fp16 && !fp16_.is_fp32_out[i];
            uint32_t img = mod_.load_var(mod_.subpass_img_type(), subpass_vars_[s_idx]);
            uint32_t tex_res = mod_.alloc_id();
            emit_inst(mod_.sec_body_, SpvOpImageRead, {mod_.t_v4f32_, tex_res, img, mod_.const_v2i32(0, 0)});
            mod_.relaxed(tex_res, tex_res_fp16);
            if (is_r16f_ia) {
                uint32_t rx = mod_.extract(mod_.t_f32_, tex_res, 0u, tex_res_fp16);
                uint32_t one = mod_.const_f32(1.0f);
                tex_res = mod_.make_v4(rx, one, one, one, tex_res_fp16);
            }
            uint32_t sswiz = decode_swizzle(samp.token);
            if (sswiz != 0xE4u) {
                tex_res = mod_.shuffle(mod_.t_v4f32_, tex_res, tex_res,
                                       {sswiz & 3u, (sswiz >> 2) & 3u, (sswiz >> 4) & 3u, (sswiz >> 6) & 3u},
                                       tex_res_fp16);
            }
            write_dst(i, dst, tex_res, tex_res_fp16);
            return;
        }

        const bool is_hw_pcf = ps_.is_ps && (stype != SAMP_CUBE && stype != SAMP_VOLUME) &&
                               (((opts_.hw_pcf_mask >> s_idx) & 1u) != 0u);
        uint32_t cv = read_src(i, coord, 0xFu, false);
        uint32_t si_ty = is_hw_pcf
            ? mod_.sampled_depth_img_type(Dim2D)
            : mod_.sampled_img_type(stype == SAMP_CUBE ? DimCube : stype == SAMP_VOLUME ? Dim3D : Dim2D);
        uint32_t si = samp_vars_[s_idx] ? mod_.load_var(si_ty, samp_vars_[s_idx]) : 0u;
        if (!si) {
            write_dst(i, dst, mod_.const_v4f32_splat(0.0f), false);
            return;
        }

        uint32_t tex_res = 0u;
        if (stype == SAMP_CUBE || stype == SAMP_VOLUME) {
            uint32_t crd = mod_.shuffle(mod_.t_v3f32_, cv, cv, {0u, 1u, 2u});
            if (insn.op == OP_TEXLDL) {
                uint32_t lod = mod_.extract(mod_.t_f32_, cv, 3);
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, crd, ImgOpLod, lod});
            } else if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                uint32_t dx4 = read_src(i, insn.ops[3], 0xFu, false);
                uint32_t dy4 = read_src(i, insn.ops[4], 0xFu, false);
                uint32_t dx = mod_.shuffle(mod_.t_v3f32_, dx4, dx4, {0u, 1u, 2u});
                uint32_t dy = mod_.shuffle(mod_.t_v3f32_, dy4, dy4, {0u, 1u, 2u});
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, crd, ImgOpGrad, dx, dy});
            } else if (insn.op == OP_TEXLD && (insn.spec & 3u) == 2u) {
                uint32_t bias = mod_.extract(mod_.t_f32_, cv, 3);
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleImplicitLod, {mod_.t_v4f32_, tex_res, si, crd, ImgOpBias, bias});
            } else if (!ps_.is_ps) {
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, crd, ImgOpLod, mod_.const_f32(0.0f)});
            } else {
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleImplicitLod, {mod_.t_v4f32_, tex_res, si, crd});
            }
        } else {
            uint32_t uv = mod_.shuffle(mod_.t_v2f32_, cv, cv, {0u, 1u});
            uint32_t ref_z = mod_.extract(mod_.t_f32_, cv, 2);
            if (ps_.is_ps) {
                if (insn.op == OP_TEXLD && (insn.spec & 3u) == 1u) {
                    uint32_t invw = mod_.binop(SpvOpFDiv, mod_.t_f32_, mod_.const_f32(1.0f), mod_.extract(mod_.t_f32_, cv, 3));
                    uv = mod_.binop(SpvOpVectorTimesScalar, mod_.t_v2f32_, uv, invw);
                    ref_z = mod_.binop(SpvOpFMul, mod_.t_f32_, ref_z, invw);
                } else {
                    uint32_t pmask = mod_.load_pc(7u, mod_.t_u32_);
                    uint32_t pbit = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_,
                        mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, pmask, mod_.const_u32(s_idx)), mod_.const_u32(1u));
                    uint32_t pcond = mod_.binop(SpvOpINotEqual, mod_.t_bool_, pbit, mod_.const_u32(0u));
                    uint32_t cw = mod_.extract(mod_.t_f32_, cv, 3);
                    uint32_t invw = mod_.select_val(mod_.t_f32_, pcond, mod_.binop(SpvOpFDiv, mod_.t_f32_, mod_.const_f32(1.0f), cw), mod_.const_f32(1.0f));
                    uv = mod_.binop(SpvOpVectorTimesScalar, mod_.t_v2f32_, uv, invw);
                    ref_z = mod_.binop(SpvOpFMul, mod_.t_f32_, ref_z, invw);
                }
                if (((opts_.rt_uv_scale_samp_mask >> s_idx) & 1u) != 0u) {
                    uv = mod_.binop(SpvOpFMul, mod_.t_v2f32_, uv, mod_.load_pc(13u, mod_.t_v2f32_));
                }
            }
            const bool is_r32f_vogel = (i < r32f_tex_.size() && r32f_tex_[i].active && !is_hw_pcf);
            if (is_hw_pcf) {
                /* 4-tap hardware OpImageSampleDref* PCF for D24S8/D16 shadow maps (compareEnable=VK_TRUE) */
                uint32_t inv_sz = mod_.query_tex_inv_size_2d(si, true);
                uint32_t inv_x = mod_.extract(mod_.t_f32_, inv_sz, 0u);
                uint32_t inv_y = mod_.extract(mod_.t_f32_, inv_sz, 1u);
                static const float kPcf4[4][2] = {
                    { 0.35f,  0.90f}, {-0.90f,  0.35f},
                    {-0.35f, -0.90f}, { 0.90f, -0.35f}
                };
                uint32_t lod_v = (insn.op == OP_TEXLDL) ? mod_.extract(mod_.t_f32_, cv, 3) : 0u;
                uint32_t dx_v = 0u, dy_v = 0u;
                if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                    uint32_t dx4 = read_src(i, insn.ops[3], 0xFu, false);
                    uint32_t dy4 = read_src(i, insn.ops[4], 0xFu, false);
                    dx_v = mod_.shuffle(mod_.t_v2f32_, dx4, dx4, {0u, 1u});
                    dy_v = mod_.shuffle(mod_.t_v2f32_, dy4, dy4, {0u, 1u});
                }
                uint32_t bias_v = (insn.op == OP_TEXLD && (insn.spec & 3u) == 2u) ? mod_.extract(mod_.t_f32_, cv, 3) : 0u;
                uint32_t pcf_sum = 0u;
                for (int ti = 0; ti < 4; ++ti) {
                    uint32_t off = mod_.make_v2(
                        mod_.binop(SpvOpFMul, mod_.t_f32_, inv_x, mod_.const_f32(kPcf4[ti][0])),
                        mod_.binop(SpvOpFMul, mod_.t_f32_, inv_y, mod_.const_f32(kPcf4[ti][1])));
                    uint32_t tuv = mod_.binop(SpvOpFAdd, mod_.t_v2f32_, uv, off);
                    uint32_t dref_res = mod_.alloc_id();
                    if (insn.op == OP_TEXLDL) {
                        emit_inst(mod_.sec_body_, SpvOpImageSampleDrefExplicitLod, {mod_.t_f32_, dref_res, si, tuv, ref_z, ImgOpLod, lod_v});
                    } else if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                        emit_inst(mod_.sec_body_, SpvOpImageSampleDrefExplicitLod, {mod_.t_f32_, dref_res, si, tuv, ref_z, ImgOpGrad, dx_v, dy_v});
                    } else if (insn.op == OP_TEXLD && (insn.spec & 3u) == 2u) {
                        emit_inst(mod_.sec_body_, SpvOpImageSampleDrefImplicitLod, {mod_.t_f32_, dref_res, si, tuv, ref_z, ImgOpBias, bias_v});
                    } else {
                        emit_inst(mod_.sec_body_, SpvOpImageSampleDrefImplicitLod, {mod_.t_f32_, dref_res, si, tuv, ref_z});
                    }
                    pcf_sum = (ti == 0) ? dref_res : mod_.binop(SpvOpFAdd, mod_.t_f32_, pcf_sum, dref_res);
                }
                uint32_t pcf_avg = mod_.binop(SpvOpFMul, mod_.t_f32_, pcf_sum, mod_.const_f32(0.25f));
                tex_res = mod_.splat_v4(pcf_avg);
            } else if (is_r32f_vogel) {
                /* Daytime FMT_R32F: STRICT FP32 sample (NO OpImageSampleDref!), capture UV & inv_sz for Vogel compare-then-filter */
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, uv, ImgOpLod, mod_.const_f32(0.0f)});
                uint32_t inv_sz = mod_.query_tex_inv_size_2d(si, false);
                r32f_tex_[i].samp_id = si;
                mod_.store_var(r32f_tex_[i].uv_var, uv);
                mod_.store_var(r32f_tex_[i].inv_var, inv_sz);
                uint32_t z0 = mod_.extract(mod_.t_f32_, tex_res, 0u);
                mod_.store_var(r32f_tex_[i].z0_var, z0);
            } else {
                if (insn.op == OP_TEXLDL) {
                    uint32_t lod = mod_.extract(mod_.t_f32_, cv, 3);
                    tex_res = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, uv, ImgOpLod, lod});
                } else if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                    uint32_t dx4 = read_src(i, insn.ops[3], 0xFu, false);
                    uint32_t dy4 = read_src(i, insn.ops[4], 0xFu, false);
                    uint32_t dx = mod_.shuffle(mod_.t_v2f32_, dx4, dx4, {0u, 1u});
                    uint32_t dy = mod_.shuffle(mod_.t_v2f32_, dy4, dy4, {0u, 1u});
                    tex_res = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, uv, ImgOpGrad, dx, dy});
                } else if (insn.op == OP_TEXLD && (insn.spec & 3u) == 2u) {
                    uint32_t bias = mod_.extract(mod_.t_f32_, cv, 3);
                    tex_res = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpImageSampleImplicitLod, {mod_.t_v4f32_, tex_res, si, uv, ImgOpBias, bias});
                } else if (!ps_.is_ps) {
                    tex_res = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, uv, ImgOpLod, mod_.const_f32(0.0f)});
                } else {
                    tex_res = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpImageSampleImplicitLod, {mod_.t_v4f32_, tex_res, si, uv});
                }

                if (ps_.is_ps) {
                    uint32_t dmask = mod_.load_pc(6u, mod_.t_u32_);
                    uint32_t dbit = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_,
                        mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, dmask, mod_.const_u32(s_idx)), mod_.const_u32(1u));
                    uint32_t dcond = mod_.binop(SpvOpINotEqual, mod_.t_bool_, dbit, mod_.const_u32(0u));
                    uint32_t sr = mod_.extract(mod_.t_f32_, tex_res, 0);
                    uint32_t pass = mod_.binop(SpvOpFOrdLessThanEqual, mod_.t_bool_, ref_z, sr);
                    uint32_t dval = mod_.splat_v4(mod_.select_val(mod_.t_f32_, pass, mod_.const_f32(1.0f), mod_.const_f32(0.0f)));
                    tex_res = mod_.select_val(mod_.t_v4f32_, dcond, dval, tex_res);
                }
            }
        }

        const bool is_depth_samp = ps_.is_ps && (((opts_.depth_sampler_mask >> s_idx) & 1u) != 0u);
        const bool is_r32f_s     = (i < r32f_tex_.size() && r32f_tex_[i].active && !is_hw_pcf);
        const bool tex_res_fp16  = ps_.is_ps && !is_depth_samp && !is_r32f_s && fp16_.enabled && !opts_.disable_fp16 && !fp16_.is_fp32_out[i];
        uint32_t sswiz = decode_swizzle(samp.token);
        if (sswiz != 0xE4u) {
            tex_res = mod_.shuffle(mod_.t_v4f32_, tex_res, tex_res, {sswiz & 3u, (sswiz >> 2) & 3u, (sswiz >> 4) & 3u, (sswiz >> 6) & 3u}, tex_res_fp16);
        }
        /* Schlick Fresnel clearcoat: F = 0.04 + 0.96 * pow(1 - saturate(|dot(N, V)|), 5) on RGB, preserve Alpha */
        if (ps_.is_ps && i < schlick_tex_dp3_var_.size() && schlick_tex_dp3_var_[i] != 0u) {
            uint32_t ndv = mod_.load_var(mod_.t_f32_, schlick_tex_dp3_var_[i]);
            uint32_t sat_nv = mod_.ext(GLSL_NClamp, mod_.t_f32_, {mod_.ext(GLSL_FAbs, mod_.t_f32_, {ndv}), mod_.const_f32(0.0f), mod_.const_f32(1.0f)});
            uint32_t om  = mod_.binop(SpvOpFSub, mod_.t_f32_, mod_.const_f32(1.0f), sat_nv);
            uint32_t om2 = mod_.binop(SpvOpFMul, mod_.t_f32_, om, om);
            uint32_t om5 = mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.binop(SpvOpFMul, mod_.t_f32_, om2, om2), om);
            uint32_t fresnel = mod_.binop(SpvOpFAdd, mod_.t_f32_, mod_.const_f32(0.04f),
                                          mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.const_f32(0.96f), om5));
            uint32_t r = mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.extract(mod_.t_f32_, tex_res, 0u, tex_res_fp16), fresnel);
            uint32_t g = mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.extract(mod_.t_f32_, tex_res, 1u, tex_res_fp16), fresnel);
            uint32_t b = mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.extract(mod_.t_f32_, tex_res, 2u, tex_res_fp16), fresnel);
            uint32_t a = mod_.extract(mod_.t_f32_, tex_res, 3u, tex_res_fp16);
            tex_res = mod_.make_v4(r, g, b, a);
        }
        write_dst(i, dst, tex_res, tex_res_fp16);
        if (is_r32f_s) {
            uint32_t base = 0u;
            if (track_reg_slot(dst, &base) && base + 4u <= reg_shadow_.size()) {
                const uint32_t wm = decode_wmask(dst.token);
                for (uint32_t l = 0u; l < 4u; ++l) {
                    if ((wm >> l) & 1u) {
                        reg_shadow_[base + l] = RegShadowTrack{1u, 1, static_cast<uint16_t>(i)};
                    }
                }
            }
        } else {
            clear_shadow_dst(dst);
        }
    }

    void emit_matrix_mul(size_t i, const Instruction &insn, int rows, int cols) {
        const Operand &dst = insn.ops[0];
        const Operand &s0  = insn.ops[1];
        const Operand &s1  = insn.ops[2];
        uint32_t v0 = read_src(i, s0, 0xFu, false);
        uint32_t c_ty = mod_.vec_f32_type(static_cast<uint32_t>(cols));
        uint32_t v0_c = (cols == 4) ? v0 : (cols == 3)
            ? mod_.shuffle(c_ty, v0, v0, {0u, 1u, 2u})
            : mod_.shuffle(c_ty, v0, v0, {0u, 1u});
        uint32_t e[4] = {mod_.const_f32(0.0f), mod_.const_f32(0.0f), mod_.const_f32(0.0f), mod_.const_f32(1.0f)};
        for (int r = 0; r < rows; ++r) {
            uint32_t row_reg = 0u;
            if (s1.rtype == REG_CONST) {
                row_reg = emit_const_read(s1.rnum + static_cast<uint32_t>(r), &s1);
            } else if (s1.rtype == REG_TEMP) {
                row_reg = read_temp_vec4(i, s1.rnum + static_cast<uint32_t>(r), 0xE4u, 0xFu, false);
            } else {
                Operand tmp = s1; tmp.rnum += static_cast<uint32_t>(r);
                row_reg = read_src(i, tmp, 0xFu, false);
            }
            uint32_t rc = (cols == 4) ? row_reg : (cols == 3)
                ? mod_.shuffle(c_ty, row_reg, row_reg, {0u, 1u, 2u})
                : mod_.shuffle(c_ty, row_reg, row_reg, {0u, 1u});
            e[r] = mod_.binop(SpvOpDot, mod_.t_f32_, v0_c, rc);
        }
        write_dst(i, dst, mod_.make_v4(e[0], e[1], e[2], e[3]), false);
    }

    bool emit_body(std::string &err) {
        const uint32_t z4 = mod_.const_v4f32_splat(0.0f);
        const uint32_t o4 = mod_.const_v4f32_splat(1.0f);
        reg_shadow_.assign(64u * 4u, RegShadowTrack{});

        for (size_t i = 0; i < ps_.insns.size(); ++i) {
            if (i < insn_live_.size() && !insn_live_[i]) continue;
            const auto &insn = ps_.insns[i];
            if (insn.op != OP_ELSE && insn.op != OP_ENDIF && insn.op != OP_ENDREP && insn.op != OP_ENDLOOP) {
                stat_total_++;
            }
            const bool adreno_fp16 = (opts_.disable_fp16 == 0 && opts_.strict_fp16_taint == 0);
            const bool exec16 = ps_.is_ps && !opts_.disable_fp16 &&
                                fp16_.can_exec_fp16(ps_, opts_.ps_allowed_loc_mask, i, adreno_fp16);
            if (exec16 && insn_has_dst(insn.op)) stat_fp16_++;

            auto src = [&](size_t k, bool f16) -> uint32_t {
                return read_src(i, insn.ops[k], operand_needed_lanes(insn, k), f16);
            };

            switch (insn.op) {
                case OP_NOP:
                    break;

                case OP_MOV:
                    if (insn.ops.size() < 2) { err = "MOV operands"; return false; }
                    if (insn.ops[0].rtype == REG_ADDR_TEX && !ps_.is_ps && a0_var_) {
                        uint32_t s = src(1, false);
                        uint32_t rv = mod_.ext(GLSL_RoundEven, mod_.t_v4f32_, {s});
                        uint32_t iv = mod_.unop(SpvOpConvertFToS, mod_.t_v4i32_, rv);
                        uint32_t wm = decode_wmask(insn.ops[0].token);
                        if (wm == 0xFu) mod_.store_var(a0_var_, iv);
                        else if (wm != 0u) {
                            uint32_t old = mod_.load_var(mod_.t_v4i32_, a0_var_);
                            mod_.store_var(a0_var_, mod_.shuffle(mod_.t_v4i32_, old, iv, {
                                (wm & 1u) ? 4u : 0u, (wm & 2u) ? 5u : 1u,
                                (wm & 4u) ? 6u : 2u, (wm & 8u) ? 7u : 3u}));
                        }
                    } else {
                        RegShadowTrack src_tks[4]{};
                        if (!reg_shadow_.empty()) {
                            for (uint32_t l = 0u; l < 4u; ++l) src_tks[l] = read_shadow_lane(insn.ops[1], l);
                        }
                        write_dst(i, insn.ops[0], src(1, exec16), exec16);
                        uint32_t base = 0u;
                        const uint32_t dst_mod = decode_dst_mod(insn.ops[0].token);
                        if (dst_mod == 0u && decode_dst_shift(insn.ops[0].token) == 0u &&
                            track_reg_slot(insn.ops[0], &base) && base + 4u <= reg_shadow_.size()) {
                            const uint32_t wm = decode_wmask(insn.ops[0].token);
                            for (uint32_t l = 0u; l < 4u; ++l) {
                                if ((wm >> l) & 1u) reg_shadow_[base + l] = src_tks[l];
                            }
                        } else {
                            clear_shadow_dst(insn.ops[0]);
                        }
                    }
                    break;

                case OP_MOVA:
                    if (insn.ops.size() < 2) { err = "MOVA operands"; return false; }
                    if (a0_var_) {
                        uint32_t s = src(1, false);
                        uint32_t rv = mod_.ext(GLSL_RoundEven, mod_.t_v4f32_, {s});
                        uint32_t iv = mod_.unop(SpvOpConvertFToS, mod_.t_v4i32_, rv);
                        uint32_t wm = decode_wmask(insn.ops[0].token);
                        if (wm == 0xFu) mod_.store_var(a0_var_, iv);
                        else if (wm != 0u) {
                            uint32_t old = mod_.load_var(mod_.t_v4i32_, a0_var_);
                            mod_.store_var(a0_var_, mod_.shuffle(mod_.t_v4i32_, old, iv, {
                                (wm & 1u) ? 4u : 0u, (wm & 2u) ? 5u : 1u,
                                (wm & 4u) ? 6u : 2u, (wm & 8u) ? 7u : 3u}));
                        }
                    }
                    break;

                case OP_ADD: {
                    RegShadowTrack tk1[4]{}, tk2[4]{};
                    if (!reg_shadow_.empty()) {
                        for (uint32_t l = 0u; l < 4u; ++l) {
                            tk1[l] = read_shadow_lane(insn.ops[1], l);
                            tk2[l] = read_shadow_lane(insn.ops[2], l);
                        }
                    }
                    bool any_sh = false;
                    for (uint32_t l = 0u; l < 4u; ++l) {
                        if (tk1[l].kind != 0u || tk2[l].kind != 0u) { any_sh = true; break; }
                    }
                    const bool op16 = any_sh ? false : exec16;
                    write_dst(i, insn.ops[0], mod_.binop(SpvOpFAdd, mod_.t_v4f32_, src(1, op16), src(2, op16), op16), op16);
                    uint32_t base = 0u;
                    if (any_sh && decode_dst_mod(insn.ops[0].token) == 0u && decode_dst_shift(insn.ops[0].token) == 0u &&
                        track_reg_slot(insn.ops[0], &base) && base + 4u <= reg_shadow_.size()) {
                        const uint32_t wm = decode_wmask(insn.ops[0].token);
                        for (uint32_t l = 0u; l < 4u; ++l) {
                            if (!((wm >> l) & 1u)) continue;
                            if (tk1[l].kind != 0u && tk2[l].kind == 0u)      reg_shadow_[base + l] = tk1[l];
                            else if (tk2[l].kind != 0u && tk1[l].kind == 0u) reg_shadow_[base + l] = tk2[l];
                            else                                             reg_shadow_[base + l] = RegShadowTrack{};
                        }
                    } else {
                        clear_shadow_dst(insn.ops[0]);
                    }
                    break;
                }
                case OP_SUB: {
                    RegShadowTrack tk1[4]{}, tk2[4]{};
                    if (!reg_shadow_.empty()) {
                        for (uint32_t l = 0u; l < 4u; ++l) {
                            tk1[l] = read_shadow_lane(insn.ops[1], l);
                            tk2[l] = read_shadow_lane(insn.ops[2], l);
                        }
                    }
                    bool any_sh = false;
                    for (uint32_t l = 0u; l < 4u; ++l) {
                        if (tk1[l].kind != 0u || tk2[l].kind != 0u) { any_sh = true; break; }
                    }
                    const bool op16 = any_sh ? false : exec16;
                    write_dst(i, insn.ops[0], mod_.binop(SpvOpFSub, mod_.t_v4f32_, src(1, op16), src(2, op16), op16), op16);
                    uint32_t base = 0u;
                    if (any_sh && decode_dst_mod(insn.ops[0].token) == 0u && decode_dst_shift(insn.ops[0].token) == 0u &&
                        track_reg_slot(insn.ops[0], &base) && base + 4u <= reg_shadow_.size()) {
                        const uint32_t wm = decode_wmask(insn.ops[0].token);
                        for (uint32_t l = 0u; l < 4u; ++l) {
                            if (!((wm >> l) & 1u)) continue;
                            if (tk1[l].kind != 0u && tk2[l].kind == 0u) {
                                reg_shadow_[base + l] = tk1[l];
                            } else if (tk2[l].kind != 0u && tk1[l].kind == 0u) {
                                RegShadowTrack nt = tk2[l];
                                nt.sign = static_cast<int8_t>(-nt.sign);
                                reg_shadow_[base + l] = nt;
                            } else {
                                reg_shadow_[base + l] = RegShadowTrack{};
                            }
                        }
                    } else {
                        clear_shadow_dst(insn.ops[0]);
                    }
                    break;
                }
                case OP_MUL: write_dst(i, insn.ops[0], mod_.binop(SpvOpFMul, mod_.t_v4f32_, src(1, exec16), src(2, exec16), exec16), exec16); break;
                case OP_MAD: write_dst(i, insn.ops[0], mod_.ext(GLSL_Fma, mod_.t_v4f32_, {src(1, exec16), src(2, exec16), src(3, exec16)}, exec16), exec16); break;
                case OP_MIN: write_dst(i, insn.ops[0], mod_.ext(GLSL_FMin, mod_.t_v4f32_, {src(1, exec16), src(2, exec16)}, exec16), exec16); break;
                case OP_MAX: write_dst(i, insn.ops[0], mod_.ext(GLSL_FMax, mod_.t_v4f32_, {src(1, exec16), src(2, exec16)}, exec16), exec16); break;
                case OP_FRC: write_dst(i, insn.ops[0], mod_.ext(GLSL_Fract, mod_.t_v4f32_, {src(1, exec16)}, exec16), exec16); break;
                case OP_ABS: write_dst(i, insn.ops[0], mod_.ext(GLSL_FAbs, mod_.t_v4f32_, {src(1, exec16)}, exec16), exec16); break;
                case OP_SGN: write_dst(i, insn.ops[0], mod_.ext(GLSL_FSign, mod_.t_v4f32_, {src(1, exec16)}, exec16), exec16); break;
                case OP_LRP: write_dst(i, insn.ops[0], mod_.ext(GLSL_FMix, mod_.t_v4f32_, {src(3, exec16), src(2, exec16), src(1, exec16)}, exec16), exec16); break;

                case OP_RCP: {
                    uint32_t sx = mod_.extract(mod_.t_f32_, src(1, false), 0);
                    uint32_t q  = mod_.binop(SpvOpFDiv, mod_.t_f32_, mod_.const_f32(1.0f), sx);
                    uint32_t cl = mod_.ext(GLSL_NClamp, mod_.t_f32_, {q, mod_.const_f32(-1e20f), mod_.const_f32(1e20f)});
                    write_dst(i, insn.ops[0], mod_.splat_v4(cl), false);
                    break;
                }
                case OP_RSQ: {
                    uint32_t ax = mod_.ext(GLSL_FAbs, mod_.t_f32_, {mod_.extract(mod_.t_f32_, src(1, false), 0)});
                    uint32_t sa = mod_.ext(GLSL_NMax, mod_.t_f32_, {ax, mod_.const_f32(1.17549435e-38f)});
                    write_dst(i, insn.ops[0], mod_.splat_v4(mod_.ext(GLSL_InverseSqrt, mod_.t_f32_, {sa})), false);
                    break;
                }
                case OP_EXP: {
                    uint32_t sx = mod_.extract(mod_.t_f32_, src(1, false), 0);
                    write_dst(i, insn.ops[0], mod_.splat_v4(mod_.ext(GLSL_Exp2, mod_.t_f32_, {sx})), false);
                    break;
                }
                case OP_LOG: {
                    uint32_t ax = mod_.ext(GLSL_FAbs, mod_.t_f32_, {mod_.extract(mod_.t_f32_, src(1, false), 0)});
                    uint32_t sa = mod_.ext(GLSL_NMax, mod_.t_f32_, {ax, mod_.const_f32(1.17549435e-38f)});
                    write_dst(i, insn.ops[0], mod_.splat_v4(mod_.ext(GLSL_Log2, mod_.t_f32_, {sa})), false);
                    break;
                }
                case OP_POW: {
                    uint32_t x = mod_.ext(GLSL_FAbs, mod_.t_f32_, {mod_.extract(mod_.t_f32_, src(1, false), 0)});
                    uint32_t y = mod_.extract(mod_.t_f32_, src(2, false), 0);
                    uint32_t x0 = mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, x, mod_.const_f32(0.0f));
                    uint32_t y0 = mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, y, mod_.const_f32(0.0f));
                    uint32_t xy0 = mod_.binop(SpvOpLogicalAnd, mod_.t_bool_, x0, y0);
                    uint32_t safe_x = mod_.select_val(mod_.t_f32_, x0, mod_.const_f32(1.0f), x);
                    uint32_t pw = mod_.ext(GLSL_Pow, mod_.t_f32_, {safe_x, y});
                    uint32_t rz = mod_.select_val(mod_.t_f32_, x0, mod_.const_f32(0.0f), pw);
                    uint32_t fin = mod_.select_val(mod_.t_f32_, xy0, mod_.const_f32(1.0f), rz);
                    write_dst(i, insn.ops[0], mod_.splat_v4(fin), false);
                    break;
                }
                case OP_DP3: {
                    const bool keep_f32 = (i < schlick_dp3_var_.size() && schlick_dp3_var_[i] != 0u);
                    const bool d16 = keep_f32 ? false : exec16;
                    uint32_t a = src(1, d16), b = src(2, d16);
                    uint32_t a3 = mod_.shuffle(mod_.t_v3f32_, a, a, {0u, 1u, 2u}, d16);
                    uint32_t b3 = mod_.shuffle(mod_.t_v3f32_, b, b, {0u, 1u, 2u}, d16);
                    uint32_t dv = mod_.binop(SpvOpDot, mod_.t_f32_, a3, b3, d16);
                    if (keep_f32) mod_.store_var(schlick_dp3_var_[i], dv);
                    write_dst(i, insn.ops[0], mod_.splat_v4(dv, d16), d16);
                    clear_shadow_dst(insn.ops[0]);
                    break;
                }
                case OP_DP4: {
                    uint32_t a = src(1, exec16), b = src(2, exec16);
                    write_dst(i, insn.ops[0], mod_.splat_v4(mod_.binop(SpvOpDot, mod_.t_f32_, a, b, exec16), exec16), exec16);
                    break;
                }
                case OP_DP2ADD: {
                    uint32_t a = src(1, exec16), b = src(2, exec16), c = src(3, exec16);
                    uint32_t a2 = mod_.shuffle(mod_.t_v2f32_, a, a, {0u, 1u}, exec16);
                    uint32_t b2 = mod_.shuffle(mod_.t_v2f32_, b, b, {0u, 1u}, exec16);
                    uint32_t d = mod_.binop(SpvOpDot, mod_.t_f32_, a2, b2, exec16);
                    uint32_t s = mod_.binop(SpvOpFAdd, mod_.t_f32_, d, mod_.extract(mod_.t_f32_, c, 0, exec16), exec16);
                    write_dst(i, insn.ops[0], mod_.splat_v4(s, exec16), exec16);
                    break;
                }
                case OP_SLT:
                case OP_SGE: {
                    const bool is_slt = (insn.op == OP_SLT);
                    const uint32_t wm = decode_wmask(insn.ops[0].token);
                    bool any_vogel = false;
                    RegShadowTrack tk1[4]{}, tk2[4]{};
                    if (!reg_shadow_.empty()) {
                        for (uint32_t l = 0u; l < 4u; ++l) {
                            if (!((wm >> l) & 1u)) continue;
                            tk1[l] = read_shadow_lane(insn.ops[1], l);
                            tk2[l] = read_shadow_lane(insn.ops[2], l);
                            if ((tk1[l].kind != 0u) != (tk2[l].kind != 0u)) any_vogel = true;
                        }
                    }
                    if (any_vogel) {
                        uint32_t va = src(1, false), vb = src(2, false);
                        uint32_t elems[4]{mod_.const_f32(0.0f), mod_.const_f32(0.0f), mod_.const_f32(0.0f), mod_.const_f32(0.0f)};
                        const uint32_t sw1 = decode_swizzle(insn.ops[1].token), sw2 = decode_swizzle(insn.ops[2].token);
                        for (uint32_t l = 0u; l < 4u; ++l) {
                            if (!((wm >> l) & 1u)) continue;
                            bool reused = false;
                            for (uint32_t p = 0u; p < l; ++p) {
                                if (((wm >> p) & 1u) &&
                                    ((sw1 >> (l * 2u)) & 3u) == ((sw1 >> (p * 2u)) & 3u) &&
                                    ((sw2 >> (l * 2u)) & 3u) == ((sw2 >> (p * 2u)) & 3u)) {
                                    elems[l] = elems[p];
                                    reused = true;
                                    break;
                                }
                            }
                            if (reused) continue;
                            uint32_t al = mod_.extract(mod_.t_f32_, va, l);
                            uint32_t bl = mod_.extract(mod_.t_f32_, vb, l);
                            if ((tk1[l].kind != 0u) != (tk2[l].kind != 0u)) {
                                const RegShadowTrack tk = (tk1[l].kind != 0u) ? tk1[l] : RegShadowTrack{1u, static_cast<int8_t>(-tk2[l].sign), tk2[l].tex_i};
                                const auto &rti = r32f_tex_[tk.tex_i];
                                uint32_t z0 = mod_.load_var(mod_.t_f32_, rti.z0_var);
                                uint32_t base_diff = mod_.binop(SpvOpFSub, mod_.t_f32_, al, bl);
                                uint32_t s_z0 = (tk.sign >= 0) ? z0 : mod_.unop(SpvOpFNegate, mod_.t_f32_, z0);
                                uint32_t other = mod_.binop(SpvOpFSub, mod_.t_f32_, base_diff, s_z0);
                                elems[l] = emit_vogel_cov(rti, other, tk.sign, is_slt);
                            } else {
                                uint32_t cnd = mod_.binop(is_slt ? SpvOpFOrdLessThan : SpvOpFOrdGreaterThanEqual,
                                                          mod_.t_bool_, al, bl);
                                elems[l] = mod_.select_val(mod_.t_f32_, cnd, mod_.const_f32(1.0f), mod_.const_f32(0.0f));
                            }
                        }
                        write_dst(i, insn.ops[0], mod_.make_v4(elems[0], elems[1], elems[2], elems[3]), false);
                    } else {
                        uint32_t res16 = ps_.is_ps && fp16_.enabled && !fp16_.is_fp32_out[i];
                        uint32_t cnd = mod_.binop(is_slt ? SpvOpFOrdLessThan : SpvOpFOrdGreaterThanEqual,
                                                  mod_.t_v4b_, src(1, exec16), src(2, exec16));
                        write_dst(i, insn.ops[0], mod_.select_val(mod_.t_v4f32_, cnd, o4, z4, res16), res16);
                    }
                    clear_shadow_dst(insn.ops[0]);
                    break;
                }
                case OP_CMP: {
                    const uint32_t wm = decode_wmask(insn.ops[0].token);
                    bool any_vogel = false;
                    RegShadowTrack tkc[4]{};
                    if (!reg_shadow_.empty()) {
                        for (uint32_t l = 0u; l < 4u; ++l) {
                            if (!((wm >> l) & 1u)) continue;
                            tkc[l] = read_shadow_lane(insn.ops[1], l);
                            if (tkc[l].kind != 0u) any_vogel = true;
                        }
                    }
                    if (any_vogel) {
                        uint32_t vc = src(1, false), vg = src(2, false), vl = src(3, false);
                        uint32_t covs[4]{};
                        uint32_t elems[4]{mod_.const_f32(0.0f), mod_.const_f32(0.0f), mod_.const_f32(0.0f), mod_.const_f32(0.0f)};
                        const uint32_t swc = decode_swizzle(insn.ops[1].token);
                        for (uint32_t l = 0u; l < 4u; ++l) {
                            if (!((wm >> l) & 1u)) continue;
                            uint32_t cl = mod_.extract(mod_.t_f32_, vc, l);
                            uint32_t gl = mod_.extract(mod_.t_f32_, vg, l);
                            uint32_t ll = mod_.extract(mod_.t_f32_, vl, l);
                            if (tkc[l].kind != 0u) {
                                uint32_t cov = 0u;
                                for (uint32_t p = 0u; p < l; ++p) {
                                    if (((wm >> p) & 1u) && covs[p] != 0u &&
                                        ((swc >> (l * 2u)) & 3u) == ((swc >> (p * 2u)) & 3u)) {
                                        cov = covs[p];
                                        break;
                                    }
                                }
                                if (cov == 0u) {
                                    const auto &rti = r32f_tex_[tkc[l].tex_i];
                                    uint32_t z0 = mod_.load_var(mod_.t_f32_, rti.z0_var);
                                    uint32_t s_z0 = (tkc[l].sign >= 0) ? z0 : mod_.unop(SpvOpFNegate, mod_.t_f32_, z0);
                                    uint32_t other = mod_.binop(SpvOpFSub, mod_.t_f32_, cl, s_z0);
                                    cov = emit_vogel_cov(rti, other, tkc[l].sign, false);
                                }
                                covs[l] = cov;
                                elems[l] = mod_.ext(GLSL_FMix, mod_.t_f32_, {ll, gl, cov});
                            } else {
                                uint32_t cnd = mod_.binop(SpvOpFOrdGreaterThanEqual, mod_.t_bool_, cl, mod_.const_f32(0.0f));
                                elems[l] = mod_.select_val(mod_.t_f32_, cnd, gl, ll);
                            }
                        }
                        write_dst(i, insn.ops[0], mod_.make_v4(elems[0], elems[1], elems[2], elems[3]), false);
                    } else {
                        bool has_pp = (decode_dst_mod(insn.ops[0].token) & 2u) != 0u;
                        bool cmp16 = ps_.is_ps && fp16_.enabled && !fp16_.is_fp32_sink_read[i][1] &&
                                     (has_pp || !fp16_.is_operand_fp32(ps_, opts_.ps_allowed_loc_mask, i, 1, operand_needed_lanes(insn, 1), opts_.strict_fp16_taint == 0));
                        bool val16 = ps_.is_ps && fp16_.enabled && !fp16_.is_fp32_sink_def[i] &&
                                     (has_pp || (!fp16_.is_operand_fp32(ps_, opts_.ps_allowed_loc_mask, i, 2, operand_needed_lanes(insn, 2), opts_.strict_fp16_taint == 0) &&
                                                 !fp16_.is_operand_fp32(ps_, opts_.ps_allowed_loc_mask, i, 3, operand_needed_lanes(insn, 3), opts_.strict_fp16_taint == 0)));
                        uint32_t cnd = mod_.binop(SpvOpFOrdGreaterThanEqual, mod_.t_v4b_, src(1, cmp16), z4);
                        write_dst(i, insn.ops[0], mod_.select_val(mod_.t_v4f32_, cnd, src(2, val16), src(3, val16), val16), val16);
                    }
                    clear_shadow_dst(insn.ops[0]);
                    break;
                }
                case OP_NRM: {
                    uint32_t v = src(1, false);
                    uint32_t v3 = mod_.shuffle(mod_.t_v3f32_, v, v, {0u, 1u, 2u});
                    uint32_t l2 = mod_.binop(SpvOpDot, mod_.t_f32_, v3, v3);
                    uint32_t gt = mod_.binop(SpvOpFOrdGreaterThan, mod_.t_bool_, l2, mod_.const_f32(0.0f));
                    uint32_t sl2 = mod_.select_val(mod_.t_f32_, gt, l2, mod_.const_f32(1.0f));
                    uint32_t inv = mod_.select_val(mod_.t_f32_, gt, mod_.ext(GLSL_InverseSqrt, mod_.t_f32_, {sl2}), mod_.const_f32(0.0f));
                    uint32_t n3 = mod_.binop(SpvOpVectorTimesScalar, mod_.t_v3f32_, v3, inv);
                    write_dst(i, insn.ops[0], mod_.make_v4(
                        mod_.extract(mod_.t_f32_, n3, 0), mod_.extract(mod_.t_f32_, n3, 1),
                        mod_.extract(mod_.t_f32_, n3, 2), mod_.const_f32(1.0f)), false);
                    break;
                }
                case OP_LIT: {
                    uint32_t v = src(1, false);
                    uint32_t vx = mod_.extract(mod_.t_f32_, v, 0);
                    uint32_t vy = mod_.extract(mod_.t_f32_, v, 1);
                    uint32_t vw = mod_.extract(mod_.t_f32_, v, 3);
                    uint32_t ndl = mod_.ext(GLSL_FMax, mod_.t_f32_, {vx, mod_.const_f32(0.0f)});
                    uint32_t pos = mod_.binop(SpvOpFOrdGreaterThan, mod_.t_bool_, vx, mod_.const_f32(0.0f));
                    uint32_t base_s = mod_.ext(GLSL_FMax, mod_.t_f32_, {vy, mod_.const_f32(0.0f)});
                    uint32_t exp_s = mod_.ext(GLSL_FClamp, mod_.t_f32_, {vw, mod_.const_f32(-128.0f), mod_.const_f32(128.0f)});
                    uint32_t bs0 = mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, base_s, mod_.const_f32(0.0f));
                    uint32_t sb = mod_.select_val(mod_.t_f32_, bs0, mod_.const_f32(1.0f), base_s);
                    uint32_t pw = mod_.select_val(mod_.t_f32_, bs0, mod_.const_f32(0.0f), mod_.ext(GLSL_Pow, mod_.t_f32_, {sb, exp_s}));
                    uint32_t spec = mod_.select_val(mod_.t_f32_, pos, pw, mod_.const_f32(0.0f));
                    write_dst(i, insn.ops[0], mod_.make_v4(mod_.const_f32(1.0f), ndl, spec, mod_.const_f32(1.0f)), false);
                    break;
                }
                case OP_DST: {
                    uint32_t a = src(1, exec16), b = src(2, exec16);
                    write_dst(i, insn.ops[0], mod_.make_v4(
                        mod_.const_f32(1.0f),
                        mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.extract(mod_.t_f32_, a, 1, exec16), mod_.extract(mod_.t_f32_, b, 1, exec16), exec16),
                        mod_.extract(mod_.t_f32_, a, 2, exec16),
                        mod_.extract(mod_.t_f32_, b, 3, exec16), exec16), exec16);
                    break;
                }
                case OP_CRS: {
                    uint32_t a = src(1, exec16), b = src(2, exec16);
                    uint32_t a3 = mod_.shuffle(mod_.t_v3f32_, a, a, {0u, 1u, 2u}, exec16);
                    uint32_t b3 = mod_.shuffle(mod_.t_v3f32_, b, b, {0u, 1u, 2u}, exec16);
                    uint32_t c3 = mod_.ext(GLSL_Cross, mod_.t_v3f32_, {a3, b3}, exec16);
                    write_dst(i, insn.ops[0], mod_.make_v4(
                        mod_.extract(mod_.t_f32_, c3, 0, exec16), mod_.extract(mod_.t_f32_, c3, 1, exec16),
                        mod_.extract(mod_.t_f32_, c3, 2, exec16), mod_.const_f32(0.0f), exec16), exec16);
                    break;
                }
                case OP_SINCOS: {
                    uint32_t ang = mod_.extract(mod_.t_f32_, src(1, false), 0);
                    uint32_t cs = mod_.ext(GLSL_Cos, mod_.t_f32_, {ang});
                    uint32_t sn = mod_.ext(GLSL_Sin, mod_.t_f32_, {ang});
                    write_dst(i, insn.ops[0], mod_.make_v4(cs, sn, mod_.const_f32(0.0f), mod_.const_f32(1.0f)), false);
                    break;
                }
                case OP_M4x4: emit_matrix_mul(i, insn, 4, 4); break;
                case OP_M4x3: emit_matrix_mul(i, insn, 3, 4); break;
                case OP_M3x4: emit_matrix_mul(i, insn, 4, 3); break;
                case OP_M3x3: emit_matrix_mul(i, insn, 3, 3); break;
                case OP_M3x2: emit_matrix_mul(i, insn, 2, 3); break;
                case OP_DSX:  write_dst(i, insn.ops[0], mod_.unop(SpvOpDPdx, mod_.t_v4f32_, src(1, false)), false); break;
                case OP_DSY:  write_dst(i, insn.ops[0], mod_.unop(SpvOpDPdy, mod_.t_v4f32_, src(1, false)), false); break;

                case OP_TEXLD:
                case OP_TEXLDL:
                case OP_TEXLDD:
                    if (insn.ops.size() < 3) { err = "TEX operands"; return false; }
                    emit_tex_sample(i, insn);
                    break;

                case OP_TEXKILL: {
                    const Operand &opr = insn.ops[0];
                    const uint32_t wm = decode_wmask(opr.token);
                    uint32_t v = read_src(i, opr, (wm == 0xFu || wm == 0x7u) ? 7u : (wm ? wm : 7u), false);
                    uint32_t kill_cond = 0u;
                    if (wm == 0xFu || wm == 0x7u || wm == 0u) {
                        uint32_t v3 = mod_.shuffle(mod_.t_v3f32_, v, v, {0u, 1u, 2u});
                        uint32_t lt = mod_.binop(SpvOpFOrdLessThan, mod_.t_v3b_, v3, mod_.const_v4f32_splat(0.0f) ? mod_.make_v3(mod_.const_f32(0), mod_.const_f32(0), mod_.const_f32(0)) : 0u);
                        kill_cond = mod_.unop(SpvOpAny, mod_.t_bool_, lt);
                    } else {
                        std::vector<uint32_t> cs;
                        for (uint32_t b = 0; b < 4u; ++b) {
                            if (wm & (1u << b)) cs.push_back(mod_.binop(SpvOpFOrdLessThan, mod_.t_bool_, mod_.extract(mod_.t_f32_, v, b), mod_.const_f32(0.0f)));
                        }
                        kill_cond = cs[0];
                        for (size_t k = 1; k < cs.size(); ++k) kill_cond = mod_.binop(SpvOpLogicalOr, mod_.t_bool_, kill_cond, cs[k]);
                    }
                    mod_.emit_kill_if(kill_cond);
                    break;
                }

                case OP_IF:
                case OP_IFC: {
                    uint32_t cond = (insn.op == OP_IF)
                        ? read_bool_const(insn.ops[0].rnum)
                        : emit_cmp_scalar(insn.spec, mod_.extract(mod_.t_f32_, src(0, false), 0), mod_.extract(mod_.t_f32_, src(1, false), 0));
                    CfEntry cf;
                    cf.is_loop   = false;
                    cf.merge_lbl = mod_.alloc_id();
                    uint32_t then_lbl = mod_.alloc_id();
                    cf.else_lbl  = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpSelectionMerge, {cf.merge_lbl, 0u});
                    mod_.emit_cond_branch(cond, then_lbl, cf.else_lbl);
                    mod_.emit_label(then_lbl);
                    cf_stack_.push_back(cf);
                    break;
                }

                case OP_ELSE: {
                    std::fill(reg_shadow_.begin(), reg_shadow_.end(), RegShadowTrack{});
                    if (!cf_stack_.empty() && !cf_stack_.back().is_loop) {
                        auto &cf = cf_stack_.back();
                        mod_.emit_branch(cf.merge_lbl);
                        cf.has_else = true;
                        mod_.emit_label(cf.else_lbl);
                    }
                    break;
                }

                case OP_ENDIF: {
                    if (!cf_stack_.empty() && !cf_stack_.back().is_loop) {
                        auto cf = cf_stack_.back();
                        cf_stack_.pop_back();
                        mod_.emit_branch(cf.merge_lbl);
                        if (!cf.has_else) {
                            mod_.emit_label(cf.else_lbl);
                            mod_.emit_branch(cf.merge_lbl);
                        }
                        mod_.emit_label(cf.merge_lbl);
                    }
                    break;
                }

                case OP_REP:
                case OP_LOOP: {
                    std::fill(reg_shadow_.begin(), reg_shadow_.end(), RegShadowTrack{});
                    CfEntry cf;
                    cf.is_loop   = true;
                    cf.is_rep    = (insn.op == OP_REP);
                    uint32_t hdr_lbl  = mod_.alloc_id();
                    uint32_t cond_lbl = mod_.alloc_id();
                    uint32_t body_lbl = mod_.alloc_id();
                    cf.cont_lbl  = mod_.alloc_id();
                    cf.merge_lbl = mod_.alloc_id();

                    uint32_t count_val = 0u;
                    if (cf.is_rep) {
                        count_val = read_int_const_x(insn.ops[0].rnum);
                    } else {
                        uint32_t start_v = 0u, step_v = 0u;
                        count_val = read_int_const_x(insn.ops[1].rnum, &start_v, &step_v);
                        cf.step_val = step_v;
                        if (aL_var_) mod_.store_var(aL_var_, start_v);
                    }
                    cf.iter_var = mod_.add_func_var(mod_.t_i32_, mod_.const_i32(0));
                    mod_.store_var(cf.iter_var, mod_.const_i32(0));

                    mod_.emit_branch(hdr_lbl);
                    mod_.emit_label(hdr_lbl);
                    emit_inst(mod_.sec_body_, SpvOpLoopMerge, {cf.merge_lbl, cf.cont_lbl, 0u});
                    mod_.emit_branch(cond_lbl);

                    mod_.emit_label(cond_lbl);
                    uint32_t iv = mod_.load_var(mod_.t_i32_, cf.iter_var);
                    uint32_t lt = mod_.binop(SpvOpSLessThan, mod_.t_bool_, iv, count_val);
                    mod_.emit_cond_branch(lt, body_lbl, cf.merge_lbl);

                    mod_.emit_label(body_lbl);
                    cf_stack_.push_back(cf);
                    cf_stack_.back().merge_lbl = cf.merge_lbl;
                    /* Store hdr_lbl in else_lbl for clean backedge */
                    cf_stack_.back().else_lbl  = hdr_lbl;
                    break;
                }

                case OP_ENDREP:
                case OP_ENDLOOP: {
                    if (!cf_stack_.empty() && cf_stack_.back().is_loop) {
                        auto cf = cf_stack_.back();
                        cf_stack_.pop_back();
                        mod_.emit_branch(cf.cont_lbl);
                        mod_.emit_label(cf.cont_lbl);
                        uint32_t iv = mod_.load_var(mod_.t_i32_, cf.iter_var);
                        mod_.store_var(cf.iter_var, mod_.binop(SpvOpIAdd, mod_.t_i32_, iv, mod_.const_i32(1)));
                        if (!cf.is_rep && aL_var_) {
                            uint32_t al = mod_.load_var(mod_.t_i32_, aL_var_);
                            mod_.store_var(aL_var_, mod_.binop(SpvOpIAdd, mod_.t_i32_, al, cf.step_val));
                        }
                        mod_.emit_branch(cf.else_lbl);
                        mod_.emit_label(cf.merge_lbl);
                    }
                    break;
                }

                case OP_BREAK: {
                    for (auto it = cf_stack_.rbegin(); it != cf_stack_.rend(); ++it) {
                        if (it->is_loop) {
                            mod_.emit_branch(it->merge_lbl);
                            mod_.emit_label(mod_.alloc_id()); /* dead block for trailing ops */
                            break;
                        }
                    }
                    break;
                }

                case OP_BREAKC: {
                    uint32_t merge_lbl = 0u;
                    for (auto it = cf_stack_.rbegin(); it != cf_stack_.rend(); ++it) {
                        if (it->is_loop) { merge_lbl = it->merge_lbl; break; }
                    }
                    if (merge_lbl) {
                        uint32_t cnd = emit_cmp_scalar(insn.spec,
                            mod_.extract(mod_.t_f32_, src(0, false), 0),
                            mod_.extract(mod_.t_f32_, src(1, false), 0));
                        uint32_t brk_lbl  = mod_.alloc_id();
                        uint32_t cont_lbl = mod_.alloc_id();
                        emit_inst(mod_.sec_body_, SpvOpSelectionMerge, {cont_lbl, 0u});
                        mod_.emit_cond_branch(cnd, brk_lbl, cont_lbl);
                        mod_.emit_label(brk_lbl);
                        mod_.emit_branch(merge_lbl);
                        mod_.emit_label(cont_lbl);
                    }
                    break;
                }

                default: {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "unsupported SM3 opcode 0x%02X", insn.op);
                    err = buf;
                    return false;
                }
            }
            if (insn.op != OP_TEXLD && insn.op != OP_TEXLDL && insn.op != OP_TEXLDD &&
                insn.op != OP_MOV && insn.op != OP_ADD && insn.op != OP_SUB &&
                insn_has_dst(insn.op) && !insn.ops.empty()) {
                clear_shadow_dst(insn.ops[0]);
            }
        }
        return true;
    }

    void emit_vs_epilog() {
        uint32_t pos = mod_.const_v4f32(0, 0, 0, 1);
        uint32_t psize_val = 0u;
        if (ps_.major >= 3u) {
            bool pos_written = false;
            for (uint32_t i = 0; i < 16u; ++i) {
                if (!ps_.out_decls[i].declared) continue;
                const uint32_t u = ps_.out_decls[i].usage;
                const uint32_t ui = ps_.out_decls[i].uindex;
                if (u == USAGE_POSITION && ui == 0u && vs_out_local_[i]) {
                    pos = mod_.load_var(mod_.t_v4f32_, vs_out_local_[i]);
                    pos_written = true;
                } else if (u == USAGE_PSIZE && ui == 0u && vs_out_local_[i]) {
                    psize_val = mod_.extract(mod_.t_f32_, mod_.load_var(mod_.t_v4f32_, vs_out_local_[i]), 0);
                } else if (vs_out_vars_[i] && vs_out_local_[i]) {
                    uint32_t loc = 0u;
                    bool is_col = semantic_to_user_loc(u, ui, &loc) && loc <= 1u;
                    mod_.store_var(vs_out_vars_[i], mod_.load_var(mod_.t_v4f32_, vs_out_local_[i], is_col));
                }
            }
            if (!pos_written && (ps_.output_mask & 1u) && vs_out_local_[0]) {
                pos = mod_.load_var(mod_.t_v4f32_, vs_out_local_[0]);
            }
        } else {
            if (vs_l_pos_) pos = mod_.load_var(mod_.t_v4f32_, vs_l_pos_);
            if (vs_writes_sm2_pts_ && vs_l_pts_) {
                psize_val = mod_.extract(mod_.t_f32_, mod_.load_var(mod_.t_v4f32_, vs_l_pts_), 0);
            }
            if (vs_out_vars_[14] && vs_l_d0_) mod_.store_var(vs_out_vars_[14], mod_.load_var(mod_.t_v4f32_, vs_l_d0_, true));
            if (vs_out_vars_[15] && vs_l_d1_) mod_.store_var(vs_out_vars_[15], mod_.load_var(mod_.t_v4f32_, vs_l_d1_, true));
            for (uint32_t i = 0; i < 8u; ++i) {
                if (vs_out_vars_[i] && vs_out_local_[i]) mod_.store_var(vs_out_vars_[i], mod_.load_var(mod_.t_v4f32_, vs_out_local_[i]));
            }
        }

        if (vs_out_psize_) {
            if (!psize_val && vs_in_psize_idx_ >= 0 && vs_in_local_[vs_in_psize_idx_]) {
                psize_val = mod_.extract(mod_.t_f32_, mod_.load_var(mod_.t_v4f32_, vs_in_local_[vs_in_psize_idx_]), 0);
            }
            if (!psize_val) psize_val = mod_.load_pc(11u, mod_.t_f32_);
            uint32_t pmax = mod_.load_pc(12u, mod_.t_f32_);
            uint32_t cl_ps = mod_.ext(GLSL_NClamp, mod_.t_f32_, {psize_val, mod_.const_f32(1.0f), pmax});
            mod_.store_var(vs_out_psize_, cl_ps);
        }

        /* User clip planes computed in clip space BEFORE half-pixel offset / jitter */
        if (vs_out_clip_ && ubo_var_) {
            uint32_t cmask = mod_.load_pc(10u, mod_.t_u32_);
            for (uint32_t k = 0; k < 6u; ++k) {
                uint32_t sh  = mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, cmask, mod_.const_u32(k));
                uint32_t bit = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_, sh, mod_.const_u32(1u));
                uint32_t en  = mod_.binop(SpvOpINotEqual, mod_.t_bool_, bit, mod_.const_u32(0u));
                uint32_t p_ptr = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpAccessChain, {
                    mod_.ptr_type(SC_Uniform, mod_.t_v4f32_), p_ptr, ubo_var_,
                    mod_.const_i32(2), mod_.const_i32(static_cast<int32_t>(k))
                });
                uint32_t plane = mod_.load_var(mod_.t_v4f32_, p_ptr);
                uint32_t dist  = mod_.binop(SpvOpDot, mod_.t_f32_, pos, plane);
                uint32_t out_d = mod_.select_val(mod_.t_f32_, en, dist, mod_.const_f32(1.0f));
                uint32_t c_ptr = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpAccessChain, {
                    mod_.ptr_type(SC_Output, mod_.t_f32_), c_ptr, vs_out_clip_,
                    mod_.const_i32(static_cast<int32_t>(k))
                });
                mod_.store_var(c_ptr, out_d);
            }
        }

        /* Half-pixel D3D9 offset + optional SGSR v2 sub-pixel jitter (negative VP keeps +Y up) */
        uint32_t inv_vp = mod_.load_pc(0u, mod_.t_v2f32_);
        uint32_t jit    = mod_.load_pc(3u, mod_.t_v2f32_);
        uint32_t ox = mod_.binop(SpvOpFAdd, mod_.t_f32_, mod_.extract(mod_.t_f32_, inv_vp, 0), mod_.extract(mod_.t_f32_, jit, 0));
        uint32_t ny = mod_.unop(SpvOpFNegate, mod_.t_f32_, mod_.extract(mod_.t_f32_, inv_vp, 1));
        uint32_t oy = mod_.binop(SpvOpFAdd, mod_.t_f32_, ny, mod_.extract(mod_.t_f32_, jit, 1));
        uint32_t pw = mod_.extract(mod_.t_f32_, pos, 3);
        uint32_t px = mod_.binop(SpvOpFAdd, mod_.t_f32_, mod_.extract(mod_.t_f32_, pos, 0), mod_.binop(SpvOpFMul, mod_.t_f32_, ox, pw));
        uint32_t py = mod_.binop(SpvOpFAdd, mod_.t_f32_, mod_.extract(mod_.t_f32_, pos, 1), mod_.binop(SpvOpFMul, mod_.t_f32_, oy, pw));
        /* Manual swapchain preTransform (det=+1 preserves winding with negative-height viewport) */
        if (opts_.vs_pre_rot == 1u) {        /* ROTATE_90:  (x', y') = ( y, -x) */
            uint32_t rx = py;
            uint32_t ry = mod_.unop(SpvOpFNegate, mod_.t_f32_, px);
            px = rx; py = ry;
        } else if (opts_.vs_pre_rot == 2u) { /* ROTATE_180: (x', y') = (-x, -y) */
            px = mod_.unop(SpvOpFNegate, mod_.t_f32_, px);
            py = mod_.unop(SpvOpFNegate, mod_.t_f32_, py);
        } else if (opts_.vs_pre_rot == 3u) { /* ROTATE_270: (x', y') = (-y,  x) */
            uint32_t rx = mod_.unop(SpvOpFNegate, mod_.t_f32_, py);
            uint32_t ry = px;
            px = rx; py = ry;
        }
        pos = mod_.make_v4(px, py, mod_.extract(mod_.t_f32_, pos, 2), pw);
        mod_.store_var(vs_out_pos_, pos);
    }

    void emit_ps_epilog(bool emit_depth) {
        /* Dynamic alpha test from push constant ps_alpha_func (zero PSO permutation overhead!) */
        if ((ps_.output_mask & 1u) && ps_l_c_[0]) {
            uint32_t af = mod_.load_pc(9u, mod_.t_u32_);
            uint32_t en = mod_.binop(SpvOpINotEqual, mod_.t_bool_, af, mod_.const_u32(0u));
            uint32_t merge_lbl = mod_.alloc_id();
            uint32_t test_lbl  = mod_.alloc_id();
            uint32_t skip_lbl  = mod_.alloc_id();
            emit_inst(mod_.sec_body_, SpvOpSelectionMerge, {merge_lbl, 0u});
            mod_.emit_cond_branch(en, test_lbl, skip_lbl);

            mod_.emit_label(test_lbl);
            uint32_t a   = mod_.extract(mod_.t_f32_, mod_.load_var(mod_.t_v4f32_, ps_l_c_[0]), 3);
            uint32_t ref = mod_.load_pc(4u, mod_.t_f32_);
            uint32_t pass_var = mod_.add_func_var(mod_.t_bool_, mod_.const_bool(true));
            auto set_case = [&](uint32_t code, uint32_t cond) {
                uint32_t eq = mod_.binop(SpvOpIEqual, mod_.t_bool_, af, mod_.const_u32(code));
                uint32_t cur = mod_.load_var(mod_.t_bool_, pass_var);
                mod_.store_var(pass_var, mod_.select_val(mod_.t_bool_, eq, cond, cur));
            };
            set_case(1u, mod_.const_bool(false));
            set_case(2u, mod_.binop(SpvOpFOrdLessThan, mod_.t_bool_, a, ref));
            set_case(3u, mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, a, ref));
            set_case(4u, mod_.binop(SpvOpFOrdLessThanEqual, mod_.t_bool_, a, ref));
            set_case(5u, mod_.binop(SpvOpFOrdGreaterThan, mod_.t_bool_, a, ref));
            set_case(6u, mod_.binop(SpvOpFOrdNotEqual, mod_.t_bool_, a, ref));
            set_case(7u, mod_.binop(SpvOpFOrdGreaterThanEqual, mod_.t_bool_, a, ref));
            uint32_t fail = mod_.unop(SpvOpLogicalNot, mod_.t_bool_, mod_.load_var(mod_.t_bool_, pass_var));
            mod_.emit_kill_if(fail);
            mod_.emit_branch(merge_lbl);

            mod_.emit_label(skip_lbl);
            mod_.emit_branch(merge_lbl);
            mod_.emit_label(merge_lbl);
        }

        for (uint32_t i = 0; i < 4u; ++i) {
            if (ps_out_vars_[i] && ps_l_c_[i]) {
                bool fp16 = !opts_.disable_fp16 && (((opts_.ps_fp32_rt_mask >> i) & 1u) == 0u);
                uint32_t val = mod_.load_var(mod_.t_v4f32_, ps_l_c_[i], fp16);
                if ((opts_.ps_fp16_rt_clamp_mask >> i) & 1u) {
                    val = mod_.ext(GLSL_NClamp, mod_.t_v4f32_,
                                   {val, mod_.const_v4f32_splat(-65504.0f), mod_.const_v4f32_splat(65504.0f)});
                } else if ((opts_.ps_fp32_rt_mask >> i) & 1u) {
                    val = mod_.ext(GLSL_NClamp, mod_.t_v4f32_,
                                   {val, mod_.const_v4f32_splat(-1e30f), mod_.const_v4f32_splat(1e30f)});
                }
                mod_.store_var(ps_out_vars_[i], val);
            }
        }
        if (emit_depth && ps_out_depth_var_ && ps_l_depth_) {
            mod_.store_var(ps_out_depth_var_, mod_.extract(mod_.t_f32_, mod_.load_var(mod_.t_v4f32_, ps_l_depth_), 0));
        }
    }
};

/* ============================================================================
 * Built-in Helper SPIR-V Shaders
 * ============================================================================ */
static void build_vs_passthru_rhw(std::vector<uint32_t> &out, uint32_t pre_rot = 0u) {
    SpvModule m(true);
    uint32_t in_pos = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_pos, DecLocation, 0u);
    uint32_t in_c0  = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_c0, DecLocation, 1u);
    uint32_t in_c1  = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_c1, DecLocation, 2u);
    uint32_t in_t[4];
    for (uint32_t k = 0; k < 4u; ++k) { in_t[k] = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_t[k], DecLocation, 3u + k); }

    uint32_t o_pos = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_pos, DecBuiltIn, BuiltInPosition);
    uint32_t o_psz = m.add_global_var(SC_Output, m.t_f32_);   m.decorate(o_psz, DecBuiltIn, BuiltInPointSize);
    uint32_t o_c0  = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_c0, DecLocation, 0u); m.relaxed(o_c0, true);
    uint32_t o_c1  = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_c1, DecLocation, 1u); m.relaxed(o_c1, true);
    uint32_t o_t[4];
    for (uint32_t k = 0; k < 4u; ++k) { o_t[k] = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_t[k], DecLocation, 2u + k); }

    uint32_t p = m.load_var(m.t_v4f32_, in_pos);
    uint32_t inv_vp = m.load_pc(0u, m.t_v2f32_);
    uint32_t f05 = m.const_f32(0.5f), f1 = m.const_f32(1.0f), f2 = m.const_f32(2.0f);
    uint32_t nx = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFAdd, m.t_f32_, m.extract(m.t_f32_, p, 0), f05), f2), m.extract(m.t_f32_, inv_vp, 0)), f1);
    uint32_t ny = m.binop(SpvOpFSub, m.t_f32_, f1, m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFAdd, m.t_f32_, m.extract(m.t_f32_, p, 1), f05), f2), m.extract(m.t_f32_, inv_vp, 1)));
    if (pre_rot == 1u) {
        uint32_t rx = ny;
        uint32_t ry = m.unop(SpvOpFNegate, m.t_f32_, nx);
        nx = rx; ny = ry;
    } else if (pre_rot == 2u) {
        nx = m.unop(SpvOpFNegate, m.t_f32_, nx);
        ny = m.unop(SpvOpFNegate, m.t_f32_, ny);
    } else if (pre_rot == 3u) {
        uint32_t rx = m.unop(SpvOpFNegate, m.t_f32_, ny);
        uint32_t ry = nx;
        nx = rx; ny = ry;
    }
    uint32_t rhw = m.extract(m.t_f32_, p, 3);
    uint32_t gt = m.binop(SpvOpFOrdGreaterThan, m.t_bool_, m.ext(GLSL_FAbs, m.t_f32_, {rhw}), m.const_f32(1e-6f));
    uint32_t safe_r = m.select_val(m.t_f32_, gt, rhw, f1);
    uint32_t w = m.select_val(m.t_f32_, gt, m.binop(SpvOpFDiv, m.t_f32_, f1, safe_r), f1);
    m.store_var(o_pos, m.make_v4(m.binop(SpvOpFMul, m.t_f32_, nx, w), m.binop(SpvOpFMul, m.t_f32_, ny, w), m.binop(SpvOpFMul, m.t_f32_, m.extract(m.t_f32_, p, 2), w), w));
    m.store_var(o_psz, m.ext(GLSL_NClamp, m.t_f32_, {m.load_pc(11u, m.t_f32_), f1, m.load_pc(12u, m.t_f32_)}));
    m.store_var(o_c0, m.load_var(m.t_v4f32_, in_c0, true));
    m.store_var(o_c1, m.load_var(m.t_v4f32_, in_c1, true));
    for (uint32_t k = 0; k < 4u; ++k) m.store_var(o_t[k], m.load_var(m.t_v4f32_, in_t[k]));
    m.finalize(EM_Vertex, out);
}

static void build_vs_fullscreen_or_stretch(std::vector<uint32_t> &out, bool stretch, uint32_t pre_rot = 0u) {
    SpvModule m(true);
    uint32_t vid = m.add_global_var(SC_Input, m.t_u32_); m.decorate(vid, DecBuiltIn, BuiltInVertexIndex);
    uint32_t o_pos = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_pos, DecBuiltIn, BuiltInPosition);
    uint32_t o_uv  = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_uv, DecLocation, 2u);
    uint32_t ubo = stretch ? m.add_ubo(0u, 0u, 1u) : 0u;

    uint32_t id = m.load_var(m.t_u32_, vid);
    uint32_t ux_u = m.binop(SpvOpBitwiseAnd, m.t_u32_, m.binop(SpvOpShiftLeftLogical, m.t_u32_, id, m.const_u32(1u)), m.const_u32(2u));
    uint32_t uy_u = m.binop(SpvOpBitwiseAnd, m.t_u32_, id, m.const_u32(2u));
    uint32_t qx = m.unop(SpvOpConvertSToF, m.t_f32_, ux_u);
    uint32_t qy = m.unop(SpvOpConvertSToF, m.t_f32_, uy_u);
    uint32_t f1 = m.const_f32(1.0f), f2 = m.const_f32(2.0f);
    uint32_t ndcx = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, qx, f2), f1);
    uint32_t ndcy = m.binop(SpvOpFSub, m.t_f32_, f1, m.binop(SpvOpFMul, m.t_f32_, qy, f2));
    if (pre_rot == 1u) {
        uint32_t rx = ndcy;
        uint32_t ry = m.unop(SpvOpFNegate, m.t_f32_, ndcx);
        ndcx = rx; ndcy = ry;
    } else if (pre_rot == 2u) {
        ndcx = m.unop(SpvOpFNegate, m.t_f32_, ndcx);
        ndcy = m.unop(SpvOpFNegate, m.t_f32_, ndcy);
    } else if (pre_rot == 3u) {
        uint32_t rx = m.unop(SpvOpFNegate, m.t_f32_, ndcy);
        uint32_t ry = ndcx;
        ndcx = rx; ndcy = ry;
    }
    m.store_var(o_pos, m.make_v4(ndcx, ndcy, m.const_f32(0.0f), f1));

    if (stretch) {
        uint32_t ptr = m.alloc_id();
        emit_inst(m.sec_body_, SpvOpAccessChain, {m.ptr_type(SC_Uniform, m.t_v4f32_), ptr, ubo, m.const_i32(0), m.const_i32(0)});
        uint32_t r = m.load_var(m.t_v4f32_, ptr);
        uint32_t uvx = m.binop(SpvOpFAdd, m.t_f32_, m.extract(m.t_f32_, r, 0), m.binop(SpvOpFMul, m.t_f32_, qx, m.extract(m.t_f32_, r, 2)));
        uint32_t uvy = m.binop(SpvOpFAdd, m.t_f32_, m.extract(m.t_f32_, r, 1), m.binop(SpvOpFMul, m.t_f32_, qy, m.extract(m.t_f32_, r, 3)));
        m.store_var(o_uv, m.make_v4(uvx, uvy, m.const_f32(0.0f), f1));
    } else {
        m.store_var(o_uv, m.make_v4(qx, qy, m.const_f32(0.0f), f1));
    }
    m.finalize(EM_Vertex, out);
}

static void build_fs_blit_copy(std::vector<uint32_t> &out) {
    SpvModule m(true);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, true);
    uint32_t ubo   = m.add_ubo(0u, 1u, 1u); /* c0 = {uv_sx, uv_sy, 0, 0} */
    uint32_t samp  = m.add_sampler(1u, 0u, Dim2D);
    uint32_t ptr   = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpAccessChain, {m.ptr_type(SC_Uniform, m.t_v4f32_), ptr, ubo, m.const_i32(0), m.const_i32(0)});
    uint32_t p0    = m.load_var(m.t_v4f32_, ptr);
    uint32_t uv_sc = m.shuffle(m.t_v2f32_, p0, p0, {0u, 1u});
    uint32_t uv4   = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv2   = m.binop(SpvOpFMul, m.t_v2f32_, m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u}), uv_sc);
    uint32_t si    = m.load_var(m.sampled_img_type(Dim2D), samp);
    uint32_t col   = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpImageSampleImplicitLod, {m.t_v4f32_, col, si, uv2});
    m.store_var(o_col, m.make_v4(m.extract(m.t_f32_, col, 0, true), m.extract(m.t_f32_, col, 1, true),
                                 m.extract(m.t_f32_, col, 2, true), m.const_f32(0.0f), true));
    m.finalize(EM_Fragment, out);
}

/* 5-tap branchless mobile SGSR v1 spatial upscaler (RelaxedPrecision) */
static void build_fs_sgsr_v1_5tap(std::vector<uint32_t> &out) {
    SpvModule m(true);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, true);
    uint32_t ubo   = m.add_ubo(0u, 1u, 2u); /* c0 = {inv_tex_w, inv_tex_h, sharpness, edge_thresh}, c1 = {uv_sx, uv_sy, 0, 0} */
    uint32_t samp  = m.add_sampler(1u, 0u, Dim2D);

    uint32_t ptr = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpAccessChain, {m.ptr_type(SC_Uniform, m.t_v4f32_), ptr, ubo, m.const_i32(0), m.const_i32(0)});
    uint32_t params = m.load_var(m.t_v4f32_, ptr);
    uint32_t ptr1 = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpAccessChain, {m.ptr_type(SC_Uniform, m.t_v4f32_), ptr1, ubo, m.const_i32(0), m.const_i32(1)});
    uint32_t p1 = m.load_var(m.t_v4f32_, ptr1);
    uint32_t uv_sc = m.shuffle(m.t_v2f32_, p1, p1, {0u, 1u});
    uint32_t inv_w = m.extract(m.t_f32_, params, 0);
    uint32_t inv_h = m.extract(m.t_f32_, params, 1);
    uint32_t sharp = m.extract(m.t_f32_, params, 2, true);
    uint32_t eth   = m.extract(m.t_f32_, params, 3, true);

    uint32_t uv4 = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv  = m.binop(SpvOpFMul, m.t_v2f32_, m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u}), uv_sc);
    uint32_t si  = m.load_var(m.sampled_img_type(Dim2D), samp);
    auto tap = [&](float ox, float oy) -> uint32_t {
        uint32_t o = m.make_v2(m.binop(SpvOpFMul, m.t_f32_, inv_w, m.const_f32(ox)),
                               m.binop(SpvOpFMul, m.t_f32_, inv_h, m.const_f32(oy)));
        uint32_t c = m.binop(SpvOpFAdd, m.t_v2f32_, uv, o);
        uint32_t id = m.alloc_id();
        emit_inst(m.sec_body_, SpvOpImageSampleImplicitLod, {m.t_v4f32_, id, si, c});
        m.relaxed(id, true);
        return id;
    };
    uint32_t c  = tap(0.0f, 0.0f);
    uint32_t tN = tap(0.0f, -0.5f);
    uint32_t tS = tap(0.0f,  0.5f);
    uint32_t tW = tap(-0.5f, 0.0f);
    uint32_t tE = tap( 0.5f, 0.0f);

    /* Fast green-weighted luma */
    auto luma = [&](uint32_t col) -> uint32_t {
        uint32_t r = m.extract(m.t_f32_, col, 0, true);
        uint32_t g = m.extract(m.t_f32_, col, 1, true);
        uint32_t b = m.extract(m.t_f32_, col, 2, true);
        uint32_t s = m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, r, m.const_f32(0.5f), true), g, true);
        return m.binop(SpvOpFAdd, m.t_f32_, s, m.binop(SpvOpFMul, m.t_f32_, b, m.const_f32(0.5f), true), true);
    };
    uint32_t lC = luma(c), lN = luma(tN), lS = luma(tS), lW = luma(tW), lE = luma(tE);
    uint32_t lmin = m.ext(GLSL_FMin, m.t_f32_, {lC, m.ext(GLSL_FMin, m.t_f32_, {m.ext(GLSL_FMin, m.t_f32_, {lN, lS}, true), m.ext(GLSL_FMin, m.t_f32_, {lW, lE}, true)}, true)}, true);
    uint32_t lmax = m.ext(GLSL_FMax, m.t_f32_, {lC, m.ext(GLSL_FMax, m.t_f32_, {m.ext(GLSL_FMax, m.t_f32_, {lN, lS}, true), m.ext(GLSL_FMax, m.t_f32_, {lW, lE}, true)}, true)}, true);
    uint32_t edge = m.binop(SpvOpFSub, m.t_f32_, lmax, lmin, true);
    uint32_t avg  = m.binop(SpvOpVectorTimesScalar, m.t_v4f32_,
        m.binop(SpvOpFAdd, m.t_v4f32_, m.binop(SpvOpFAdd, m.t_v4f32_, tN, tS, true), m.binop(SpvOpFAdd, m.t_v4f32_, tW, tE, true), true),
        m.const_f32(0.25f), true);
    uint32_t hp   = m.binop(SpvOpFSub, m.t_v4f32_, c, avg, true);
    uint32_t wgt  = m.ext(GLSL_FClamp, m.t_f32_, {m.binop(SpvOpFMul, m.t_f32_, sharp, m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), m.binop(SpvOpFDiv, m.t_f32_, edge, m.ext(GLSL_FMax, m.t_f32_, {eth, m.const_f32(0.01f)}, true), true), true), true), m.const_f32(0.0f), m.const_f32(1.5f)}, true);
    uint32_t outc = m.binop(SpvOpFAdd, m.t_v4f32_, c, m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, hp, wgt, true), true);
    /* Clamp to neighborhood min/max to prevent ringing */
    uint32_t nmin = m.ext(GLSL_FMin, m.t_v4f32_, {c, m.ext(GLSL_FMin, m.t_v4f32_, {m.ext(GLSL_FMin, m.t_v4f32_, {tN, tS}, true), m.ext(GLSL_FMin, m.t_v4f32_, {tW, tE}, true)}, true)}, true);
    uint32_t nmax = m.ext(GLSL_FMax, m.t_v4f32_, {c, m.ext(GLSL_FMax, m.t_v4f32_, {m.ext(GLSL_FMax, m.t_v4f32_, {tN, tS}, true), m.ext(GLSL_FMax, m.t_v4f32_, {tW, tE}, true)}, true)}, true);
    uint32_t clmp = m.ext(GLSL_FClamp, m.t_v4f32_, {outc, nmin, nmax}, true);
    m.store_var(o_col, m.make_v4(m.extract(m.t_f32_, clmp, 0, true), m.extract(m.t_f32_, clmp, 1, true),
                                 m.extract(m.t_f32_, clmp, 2, true), m.const_f32(0.0f), true));
    m.finalize(EM_Fragment, out);
}

static void build_fs_null(std::vector<uint32_t> &out) {
    SpvModule m(true);
    m.finalize(EM_Fragment, out);
}

static void build_fs_vcol(std::vector<uint32_t> &out) {
    SpvModule m(true);
    uint32_t in_c0 = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_c0, DecLocation, 0u); m.relaxed(in_c0, true);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, true);
    m.store_var(o_col, m.load_var(m.t_v4f32_, in_c0, true));
    m.finalize(EM_Fragment, out);
}

static void build_fs_white(std::vector<uint32_t> &out) {
    SpvModule m(true);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, true);
    m.store_var(o_col, m.const_v4f32_splat(1.0f));
    m.finalize(EM_Fragment, out);
}

static void build_fs_local_copy(std::vector<uint32_t> &out) {
    SpvModule m(true);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, true);
    uint32_t ia    = m.add_input_attachment(2u, 1u, true, 0u);
    uint32_t img   = m.load_var(m.subpass_img_type(), ia);
    uint32_t col   = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpImageRead, {m.t_v4f32_, col, img, m.const_v2i32(0, 0)});
    m.relaxed(col, true);
    m.store_var(o_col, col);
    m.finalize(EM_Fragment, out);
}

static uint32_t load_ubo_c(SpvModule &m, uint32_t ubo, int32_t reg) {
    uint32_t ptr = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpAccessChain, {m.ptr_type(SC_Uniform, m.t_v4f32_), ptr, ubo, m.const_i32(0), m.const_i32(reg)});
    return m.load_var(m.t_v4f32_, ptr);
}

[[maybe_unused]] static uint32_t sample_2d(SpvModule &m, uint32_t si, uint32_t uv, bool fp16) {
    uint32_t id = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpImageSampleImplicitLod, {m.t_v4f32_, id, si, uv});
    m.relaxed(id, fp16);
    return id;
}

static uint32_t sample_2d_lod0(SpvModule &m, uint32_t si, uint32_t uv, bool fp16) {
    uint32_t id = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpImageSampleExplicitLod, {m.t_v4f32_, id, si, uv, ImgOpLod, m.const_f32(0.0f)});
    m.relaxed(id, fp16);
    return id;
}

static uint32_t rgb_luma(SpvModule &m, uint32_t c, bool fp16) {
    uint32_t r = m.extract(m.t_f32_, c, 0, fp16);
    uint32_t g = m.extract(m.t_f32_, c, 1, fp16);
    uint32_t b = m.extract(m.t_f32_, c, 2, fp16);
    uint32_t rb = m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFAdd, m.t_f32_, r, b, fp16), m.const_f32(0.5f), fp16);
    return m.binop(SpvOpFAdd, m.t_f32_, g, rb, fp16);
}

static uint32_t rgb_to_ycocg(SpvModule &m, uint32_t c, bool fp16) {
    uint32_t r = m.extract(m.t_f32_, c, 0, fp16);
    uint32_t g = m.extract(m.t_f32_, c, 1, fp16);
    uint32_t b = m.extract(m.t_f32_, c, 2, fp16);
    uint32_t q = m.const_f32(0.25f), h = m.const_f32(0.5f);
    uint32_t rb = m.binop(SpvOpFAdd, m.t_f32_, r, b, fp16);
    uint32_t y  = m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, rb, q, fp16), m.binop(SpvOpFMul, m.t_f32_, g, h, fp16), fp16);
    uint32_t co = m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFSub, m.t_f32_, r, b, fp16), h, fp16);
    uint32_t cg = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, g, h, fp16), m.binop(SpvOpFMul, m.t_f32_, rb, q, fp16), fp16);
    return m.make_v3(y, co, cg, fp16);
}

static uint32_t ycocg_to_rgb(SpvModule &m, uint32_t ycc, bool fp16) {
    uint32_t y  = m.extract(m.t_f32_, ycc, 0, fp16);
    uint32_t co = m.extract(m.t_f32_, ycc, 1, fp16);
    uint32_t cg = m.extract(m.t_f32_, ycc, 2, fp16);
    uint32_t t  = m.binop(SpvOpFSub, m.t_f32_, y, cg, fp16);
    uint32_t r  = m.binop(SpvOpFAdd, m.t_f32_, t, co, fp16);
    uint32_t g  = m.binop(SpvOpFAdd, m.t_f32_, y, cg, fp16);
    uint32_t b  = m.binop(SpvOpFSub, m.t_f32_, t, co, fp16);
    return m.ext(GLSL_NClamp, m.t_v3f32_, {m.make_v3(r, g, b, fp16), m.const_v3f32_splat(0.0f), m.const_v3f32_splat(1.0f)}, fp16);
}

/* AMD FSR 1.0 Pass 1: 12-tap directional Lanczos2 EASU + 2x2 anti-ringing (FP16 color, FP32 UV) */
static void build_fs_fsr1_easu(std::vector<uint32_t> &out) {
    SpvModule m(true);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, true);
    uint32_t ubo   = m.add_ubo(0u, 1u, 1u); /* c0 = {inv_src_w, inv_src_h, src_w, src_h} */
    uint32_t samp  = m.add_sampler(1u, 0u, Dim2D);

    uint32_t p0    = load_ubo_c(m, ubo, 0);
    uint32_t inv_s = m.shuffle(m.t_v2f32_, p0, p0, {0u, 1u});
    uint32_t src_s = m.shuffle(m.t_v2f32_, p0, p0, {2u, 3u});
    uint32_t uv4   = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv    = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t si    = m.load_var(m.sampled_img_type(Dim2D), samp);

    /* FP32 texel coordinates and sub-pixel fraction around center texel */
    uint32_t pp    = m.binop(SpvOpFSub, m.t_v2f32_, m.binop(SpvOpFMul, m.t_v2f32_, uv, src_s), m.const_v2f32(0.5f, 0.5f));
    uint32_t fp    = m.ext(GLSL_Floor, m.t_v2f32_, {pp});
    uint32_t f     = m.binop(SpvOpFSub, m.t_v2f32_, pp, fp);
    uint32_t base  = m.binop(SpvOpFMul, m.t_v2f32_, m.binop(SpvOpFAdd, m.t_v2f32_, fp, m.const_v2f32(0.5f, 0.5f)), inv_s);

    auto tap = [&](float ox, float oy) -> uint32_t {
        uint32_t c_uv = m.binop(SpvOpFAdd, m.t_v2f32_, base, m.binop(SpvOpFMul, m.t_v2f32_, m.const_v2f32(ox, oy), inv_s));
        return sample_2d_lod0(m, si, c_uv, true);
    };
    /* 12-tap cross-octagon footprint */
    uint32_t b = tap(0.0f, -1.0f), c = tap(1.0f, -1.0f);
    uint32_t e = tap(-1.0f, 0.0f), ff = tap(0.0f, 0.0f), g = tap(1.0f, 0.0f), h = tap(2.0f, 0.0f);
    uint32_t i = tap(-1.0f, 1.0f), j = tap(0.0f, 1.0f),  k = tap(1.0f, 1.0f), l = tap(2.0f, 1.0f);
    uint32_t n = tap(0.0f,  2.0f), o = tap(1.0f,  2.0f);

    /* Core 2x2 anti-ringing bounds */
    uint32_t min4 = m.ext(GLSL_NMin, m.t_v4f32_, {m.ext(GLSL_NMin, m.t_v4f32_, {ff, g}, true), m.ext(GLSL_NMin, m.t_v4f32_, {j, k}, true)}, true);
    uint32_t max4 = m.ext(GLSL_NMax, m.t_v4f32_, {m.ext(GLSL_NMax, m.t_v4f32_, {ff, g}, true), m.ext(GLSL_NMax, m.t_v4f32_, {j, k}, true)}, true);

    /* Edge direction & strength via central luma gradients */
    uint32_t lb = rgb_luma(m, b, true), lc = rgb_luma(m, c, true);
    uint32_t le = rgb_luma(m, e, true), lf = rgb_luma(m, ff, true), lg = rgb_luma(m, g, true), lh = rgb_luma(m, h, true);
    uint32_t li = rgb_luma(m, i, true), lj = rgb_luma(m, j, true),  lk = rgb_luma(m, k, true), ll = rgb_luma(m, l, true);
    uint32_t ln = rgb_luma(m, n, true), lo = rgb_luma(m, o, true);

    uint32_t gx = m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFSub, m.t_f32_, lg, le, true), m.binop(SpvOpFSub, m.t_f32_, lh, lf, true), true);
    gx = m.binop(SpvOpFAdd, m.t_f32_, gx, m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFSub, m.t_f32_, lk, li, true), m.binop(SpvOpFSub, m.t_f32_, ll, lj, true), true), true);
    uint32_t gy = m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFSub, m.t_f32_, lj, lb, true), m.binop(SpvOpFSub, m.t_f32_, ln, lf, true), true);
    gy = m.binop(SpvOpFAdd, m.t_f32_, gy, m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFSub, m.t_f32_, lk, lc, true), m.binop(SpvOpFSub, m.t_f32_, lo, lg, true), true), true);

    uint32_t dir_len2 = m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, gx, gx, true), m.binop(SpvOpFMul, m.t_f32_, gy, gy, true), true);
    uint32_t inv_dlen = m.ext(GLSL_InverseSqrt, m.t_f32_, {m.ext(GLSL_NMax, m.t_f32_, {dir_len2, m.const_f32(1e-4f)}, true)}, true);
    uint32_t dx = m.binop(SpvOpFMul, m.t_f32_, gx, inv_dlen, true);
    uint32_t dy = m.binop(SpvOpFMul, m.t_f32_, gy, inv_dlen, true);
    uint32_t has_edge = m.binop(SpvOpFOrdGreaterThan, m.t_bool_, dir_len2, m.const_f32(1e-3f));
    dx = m.select_val(m.t_f32_, has_edge, dx, m.const_f32(1.0f));
    dy = m.select_val(m.t_f32_, has_edge, dy, m.const_f32(0.0f));
    uint32_t str = m.ext(GLSL_NClamp, m.t_f32_, {m.binop(SpvOpFMul, m.t_f32_, dir_len2, m.const_f32(0.5f), true), m.const_f32(0.0f), m.const_f32(1.0f)}, true);
    /* Anisotropic stretch along edge perpendicular */
    uint32_t stretch = m.binop(SpvOpFMul, m.t_f32_, str, m.const_f32(0.65f), true);
    uint32_t lobe = m.binop(SpvOpFSub, m.t_f32_, m.const_f32(-0.5f), m.binop(SpvOpFMul, m.t_f32_, str, m.const_f32(0.15f), true), true);
    uint32_t clp  = m.binop(SpvOpFAdd, m.t_f32_, m.const_f32(1.0f), stretch, true);
    uint32_t s_ax = m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), m.binop(SpvOpFMul, m.t_f32_, stretch, m.const_f32(0.35f), true), true);

    uint32_t fx = m.extract(m.t_f32_, f, 0);
    uint32_t fy = m.extract(m.t_f32_, f, 1);
    uint32_t acc = m.const_v4f32_splat(0.0f);
    uint32_t wsum = m.const_f32(0.0f);
    auto accum_tap = [&](float ox, float oy, uint32_t col) {
        uint32_t rx = m.binop(SpvOpFSub, m.t_f32_, m.const_f32(ox), fx, true);
        uint32_t ry = m.binop(SpvOpFSub, m.t_f32_, m.const_f32(oy), fy, true);
        /* Rotate offset into edge frame (p = across edge, t = along edge) */
        uint32_t p  = m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, rx, dx, true), m.binop(SpvOpFMul, m.t_f32_, ry, dy, true), true);
        uint32_t t  = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, ry, dx, true), m.binop(SpvOpFMul, m.t_f32_, rx, dy, true), true);
        uint32_t ps = m.binop(SpvOpFMul, m.t_f32_, p, clp, true);
        uint32_t ts = m.binop(SpvOpFMul, m.t_f32_, t, s_ax, true);
        uint32_t d2 = m.ext(GLSL_NMin, m.t_f32_, {m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, ps, ps, true), m.binop(SpvOpFMul, m.t_f32_, ts, ts, true), true), m.const_f32(4.0f)}, true);
        /* Fast polynomial Lanczos2 approximation (exact shape of AMD FsrEasuTapF) */
        uint32_t wB = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, m.const_f32(0.4f), d2, true), m.const_f32(1.0f), true);
        uint32_t wA = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, lobe, d2, true), m.const_f32(1.0f), true);
        wB = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, wB, wB, true), m.const_f32(25.0f / 16.0f), true), m.const_f32(25.0f / 16.0f - 1.0f), true);
        wA = m.binop(SpvOpFMul, m.t_f32_, wA, wA, true);
        uint32_t w  = m.binop(SpvOpFMul, m.t_f32_, wB, wA, true);
        acc  = m.binop(SpvOpFAdd, m.t_v4f32_, acc, m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, col, w, true), true);
        wsum = m.binop(SpvOpFAdd, m.t_f32_, wsum, w, true);
    };
    accum_tap(0.0f, -1.0f, b); accum_tap(1.0f, -1.0f, c);
    accum_tap(-1.0f, 0.0f, e); accum_tap(0.0f, 0.0f, ff); accum_tap(1.0f, 0.0f, g); accum_tap(2.0f, 0.0f, h);
    accum_tap(-1.0f, 1.0f, i); accum_tap(0.0f, 1.0f, j);  accum_tap(1.0f, 1.0f, k); accum_tap(2.0f, 1.0f, l);
    accum_tap(0.0f,  2.0f, n); accum_tap(1.0f,  2.0f, o);

    uint32_t inv_w = m.binop(SpvOpFDiv, m.t_f32_, m.const_f32(1.0f), m.ext(GLSL_NMax, m.t_f32_, {wsum, m.const_f32(1e-4f)}, true), true);
    uint32_t res = m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, acc, inv_w, true);
    res = m.ext(GLSL_NClamp, m.t_v4f32_, {res, min4, max4}, true);
    m.store_var(o_col, m.make_v4(m.extract(m.t_f32_, res, 0, true), m.extract(m.t_f32_, res, 1, true),
                                 m.extract(m.t_f32_, res, 2, true), m.const_f32(1.0f), true));
    m.finalize(EM_Fragment, out);
}

/* AMD FSR 1.0 Pass 2: 5-tap cross analytical RCAS sharpening */
static void build_fs_fsr1_rcas(std::vector<uint32_t> &out) {
    SpvModule m(true);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, true);
    uint32_t ubo   = m.add_ubo(0u, 1u, 1u); /* c0 = {inv_dst_w, inv_dst_h, rcas_sharp (0.25..0.5), 0} */
    uint32_t samp  = m.add_sampler(1u, 0u, Dim2D);

    uint32_t p0    = load_ubo_c(m, ubo, 0);
    uint32_t iw    = m.extract(m.t_f32_, p0, 0);
    uint32_t ih    = m.extract(m.t_f32_, p0, 1);
    uint32_t sharp = m.extract(m.t_f32_, p0, 2, true);
    uint32_t uv4   = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv    = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t si    = m.load_var(m.sampled_img_type(Dim2D), samp);

    auto tap3 = [&](float ox, float oy) -> uint32_t {
        uint32_t c_uv = m.binop(SpvOpFAdd, m.t_v2f32_, uv, m.make_v2(m.binop(SpvOpFMul, m.t_f32_, iw, m.const_f32(ox)),
                                                                     m.binop(SpvOpFMul, m.t_f32_, ih, m.const_f32(oy))));
        uint32_t v = sample_2d_lod0(m, si, c_uv, true);
        return m.shuffle(m.t_v3f32_, v, v, {0u, 1u, 2u}, true);
    };
    uint32_t cN = tap3(0.0f, -1.0f), cW = tap3(-1.0f, 0.0f), cC = tap3(0.0f, 0.0f), cE = tap3(1.0f, 0.0f), cS = tap3(0.0f, 1.0f);
    uint32_t lN = rgb_luma(m, cN, true), lW = rgb_luma(m, cW, true), lC = rgb_luma(m, cC, true), lE = rgb_luma(m, cE, true), lS = rgb_luma(m, cS, true);
    uint32_t mn = m.ext(GLSL_NMin, m.t_f32_, {lC, m.ext(GLSL_NMin, m.t_f32_, {m.ext(GLSL_NMin, m.t_f32_, {lN, lS}, true), m.ext(GLSL_NMin, m.t_f32_, {lW, lE}, true)}, true)}, true);
    uint32_t mx = m.ext(GLSL_NMax, m.t_f32_, {lC, m.ext(GLSL_NMax, m.t_f32_, {m.ext(GLSL_NMax, m.t_f32_, {lN, lS}, true), m.ext(GLSL_NMax, m.t_f32_, {lW, lE}, true)}, true)}, true);
    uint32_t mn4 = m.ext(GLSL_NMin, m.t_f32_, {m.ext(GLSL_NMin, m.t_f32_, {lN, lS}, true), m.ext(GLSL_NMin, m.t_f32_, {lW, lE}, true)}, true);
    uint32_t mx4 = m.ext(GLSL_NMax, m.t_f32_, {m.ext(GLSL_NMax, m.t_f32_, {lN, lS}, true), m.ext(GLSL_NMax, m.t_f32_, {lW, lE}, true)}, true);
    uint32_t hitMin = m.binop(SpvOpFDiv, m.t_f32_, m.ext(GLSL_NMin, m.t_f32_, {mn, m.const_f32(1.0f)}, true),
                              m.ext(GLSL_NMax, m.t_f32_, {m.binop(SpvOpFMul, m.t_f32_, mx4, m.const_f32(4.0f), true), m.const_f32(1e-4f)}, true), true);
    uint32_t hitMax = m.binop(SpvOpFDiv, m.t_f32_, m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), mx, true),
                              m.ext(GLSL_NMax, m.t_f32_, {m.binop(SpvOpFMul, m.t_f32_, mn4, m.const_f32(4.0f), true), m.const_f32(1e-4f)}, true), true);
    uint32_t lobe = m.binop(SpvOpFMul, m.t_f32_, sharp,
        m.ext(GLSL_NClamp, m.t_f32_, {m.unop(SpvOpFNegate, m.t_f32_, m.ext(GLSL_NMin, m.t_f32_, {hitMin, hitMax}, true), true),
                                      m.const_f32(-0.1875f), m.const_f32(0.0f)}, true), true);
    uint32_t ring = m.binop(SpvOpFAdd, m.t_v3f32_, m.binop(SpvOpFAdd, m.t_v3f32_, cN, cS, true), m.binop(SpvOpFAdd, m.t_v3f32_, cW, cE, true), true);
    uint32_t num  = m.binop(SpvOpFAdd, m.t_v3f32_, cC, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, ring, lobe, true), true);
    uint32_t den  = m.binop(SpvOpFAdd, m.t_f32_, m.const_f32(1.0f), m.binop(SpvOpFMul, m.t_f32_, lobe, m.const_f32(4.0f), true), true);
    uint32_t res  = m.ext(GLSL_NClamp, m.t_v3f32_, {m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, num, m.binop(SpvOpFDiv, m.t_f32_, m.const_f32(1.0f), m.ext(GLSL_NMax, m.t_f32_, {den, m.const_f32(0.1f)}, true), true), true),
                                                    m.const_v3f32_splat(0.0f), m.const_v3f32_splat(1.0f)}, true);
    m.store_var(o_col, m.make_v4(m.extract(m.t_f32_, res, 0, true), m.extract(m.t_f32_, res, 1, true),
                                 m.extract(m.t_f32_, res, 2, true), m.const_f32(0.0f), true));
    m.finalize(EM_Fragment, out);
}

/* Qualcomm SGSR v2 Pass 1 (Convert): strict FP32 5-tap cross nearest depth dilation + D3D9 [0,1] reprojection */
static void build_fs_sgsr2_convert(std::vector<uint32_t> &out) {
    SpvModule m(false); /* Strict FP32! Never RelaxedPrecision on depth/motion */
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_md  = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_md, DecLocation, 0u);
    uint32_t ubo   = m.add_ubo(0u, 1u, 6u); /* c0={iw,ih,cam_cut,0}, c1..c4=reproj cols, c5={jx,jy,0,0} */
    uint32_t d_sam = m.add_sampler(1u, 0u, Dim2D);

    uint32_t c0 = load_ubo_c(m, ubo, 0);
    uint32_t m0 = load_ubo_c(m, ubo, 1);
    uint32_t m1 = load_ubo_c(m, ubo, 2);
    uint32_t m2 = load_ubo_c(m, ubo, 3);
    uint32_t m3 = load_ubo_c(m, ubo, 4);
    uint32_t c5 = load_ubo_c(m, ubo, 5);
    uint32_t cur_jit = m.shuffle(m.t_v2f32_, c5, c5, {0u, 1u});
    uint32_t uvs_raw = m.shuffle(m.t_v2f32_, c5, c5, {2u, 3u});
    uint32_t uvs_ok  = m.binop(SpvOpFOrdGreaterThan, m.t_v2b_, uvs_raw, m.const_v2f32(0.0f, 0.0f));
    uint32_t uv_s    = m.select_val(m.t_v2f32_, uvs_ok, uvs_raw, m.const_v2f32(1.0f, 1.0f));
    uint32_t iw = m.extract(m.t_f32_, c0, 0);
    uint32_t ih = m.extract(m.t_f32_, c0, 1);
    uint32_t cut = m.extract(m.t_f32_, c0, 2);
    uint32_t uv_max = m.binop(SpvOpFSub, m.t_v2f32_, uv_s,
        m.binop(SpvOpFMul, m.t_v2f32_, m.binop(SpvOpFMul, m.t_v2f32_, m.make_v2(iw, ih), uv_s), m.const_v2f32(0.5f, 0.5f)));

    uint32_t uv4 = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv  = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t si  = m.load_var(m.sampled_img_type(Dim2D), d_sam);

    auto samp_scaled_d = [&](uint32_t vp_uv) -> uint32_t {
        uint32_t suv = m.ext(GLSL_NClamp, m.t_v2f32_, {m.binop(SpvOpFMul, m.t_v2f32_, vp_uv, uv_s), m.const_v2f32(0.0f, 0.0f), uv_max});
        return m.extract(m.t_f32_, sample_2d_lod0(m, si, suv, false), 0);
    };
    uint32_t min_d   = samp_scaled_d(uv);
    uint32_t best_uv = uv;
    static const int kCross4[4][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
    for (int i = 0; i < 4; ++i) {
        uint32_t n_uv = m.binop(SpvOpFAdd, m.t_v2f32_, uv, m.make_v2(
            m.binop(SpvOpFMul, m.t_f32_, iw, m.const_f32(static_cast<float>(kCross4[i][0]))),
            m.binop(SpvOpFMul, m.t_f32_, ih, m.const_f32(static_cast<float>(kCross4[i][1])))));
        uint32_t nd = samp_scaled_d(n_uv);
        uint32_t closer = m.binop(SpvOpFOrdLessThan, m.t_bool_, nd, min_d);
        min_d   = m.select_val(m.t_f32_, closer, nd, min_d);
        best_uv = m.select_val(m.t_v2f32_, m.make_v2_bool(closer, closer), n_uv, best_uv);
    }

    /* Unjitter best_uv before unprojecting with unjittered invCurVP (reproj) */
    uint32_t unjit_best = m.binop(SpvOpFSub, m.t_v2f32_, best_uv, cur_jit);
    /* D3D9 NDC: x = uv.x*2 - 1, y = 1 - uv.y*2, z = depth in [0, 1], w = 1 */
    uint32_t ndc_x = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, m.extract(m.t_f32_, unjit_best, 0), m.const_f32(2.0f)), m.const_f32(1.0f));
    uint32_t ndc_y = m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), m.binop(SpvOpFMul, m.t_f32_, m.extract(m.t_f32_, unjit_best, 1), m.const_f32(2.0f)));
    uint32_t prev_c = m.binop(SpvOpFAdd, m.t_v4f32_,
        m.binop(SpvOpFAdd, m.t_v4f32_, m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, m0, ndc_x),
                                       m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, m1, ndc_y)),
        m.binop(SpvOpFAdd, m.t_v4f32_, m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, m2, min_d), m3));
    uint32_t pw     = m.extract(m.t_f32_, prev_c, 3);
    uint32_t inv_w  = m.binop(SpvOpFDiv, m.t_f32_, m.const_f32(1.0f), m.ext(GLSL_NMax, m.t_f32_, {m.ext(GLSL_FAbs, m.t_f32_, {pw}), m.const_f32(1e-6f)}));
    uint32_t p_nx   = m.binop(SpvOpFMul, m.t_f32_, m.extract(m.t_f32_, prev_c, 0), inv_w);
    uint32_t p_ny   = m.binop(SpvOpFMul, m.t_f32_, m.extract(m.t_f32_, prev_c, 1), inv_w);
    uint32_t p_uvx  = m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, p_nx, m.const_f32(0.5f)), m.const_f32(0.5f));
    uint32_t p_uvy  = m.binop(SpvOpFSub, m.t_f32_, m.const_f32(0.5f), m.binop(SpvOpFMul, m.t_f32_, p_ny, m.const_f32(0.5f)));
    uint32_t mv_x   = m.binop(SpvOpFSub, m.t_f32_, p_uvx, m.extract(m.t_f32_, unjit_best, 0));
    uint32_t mv_y   = m.binop(SpvOpFSub, m.t_f32_, p_uvy, m.extract(m.t_f32_, unjit_best, 1));

    /* Validity confidence: 0 on camera cut, behind camera (pw<=0), or prev_uv outside [0,1] */
    uint32_t ok_w   = m.binop(SpvOpFOrdGreaterThan, m.t_bool_, pw, m.const_f32(1e-5f));
    uint32_t ok_x0  = m.binop(SpvOpFOrdGreaterThanEqual, m.t_bool_, p_uvx, m.const_f32(0.0f));
    uint32_t ok_x1  = m.binop(SpvOpFOrdLessThanEqual, m.t_bool_, p_uvx, m.const_f32(1.0f));
    uint32_t ok_y0  = m.binop(SpvOpFOrdGreaterThanEqual, m.t_bool_, p_uvy, m.const_f32(0.0f));
    uint32_t ok_y1  = m.binop(SpvOpFOrdLessThanEqual, m.t_bool_, p_uvy, m.const_f32(1.0f));
    uint32_t ok_xy  = m.binop(SpvOpLogicalAnd, m.t_bool_, m.binop(SpvOpLogicalAnd, m.t_bool_, ok_x0, ok_x1),
                                                        m.binop(SpvOpLogicalAnd, m.t_bool_, ok_y0, ok_y1));
    uint32_t ok_all = m.binop(SpvOpLogicalAnd, m.t_bool_, ok_w, ok_xy);
    uint32_t is_cut = m.binop(SpvOpFOrdGreaterThan, m.t_bool_, cut, m.const_f32(0.5f));
    uint32_t conf   = m.select_val(m.t_f32_, m.binop(SpvOpLogicalAnd, m.t_bool_, ok_all, m.unop(SpvOpLogicalNot, m.t_bool_, is_cut)),
                                   m.const_f32(1.0f), m.const_f32(0.0f));
    mv_x = m.select_val(m.t_f32_, is_cut, m.const_f32(0.0f), mv_x);
    mv_y = m.select_val(m.t_f32_, is_cut, m.const_f32(0.0f), mv_y);
    m.store_var(o_md, m.make_v4(mv_x, mv_y, min_d, conf));
    m.finalize(EM_Fragment, out);
}

/* Qualcomm SGSR v2 Pass 2 (Upscale): 2-MRT (RT0=sharpened sc_image, RT1=unsharpened hist_img[write]) */
static void build_fs_sgsr2_upscale(std::vector<uint32_t> &out, uint32_t pre_rot = 0u) {
    SpvModule m(true);
    uint32_t in_uv  = m.add_global_var(SC_Input, m.t_v4f32_);  m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_shp  = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_shp, DecLocation, 0u); m.relaxed(o_shp, true);
    uint32_t o_hst  = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_hst, DecLocation, 1u); m.relaxed(o_hst, true);
    uint32_t ubo    = m.add_ubo(0u, 1u, 4u); /* c0={isw,ish,sw,sh}, c1={jx,jy,cam_cut,sharp}, c2={idw,idh,alpha,gamma}, c3={drs_sx,drs_sy,mv_sx,mv_sy} */
    uint32_t s_col  = m.add_sampler(1u, 0u, Dim2D);
    uint32_t s_mvd  = m.add_sampler(1u, 1u, Dim2D);
    uint32_t s_hst  = m.add_sampler(1u, 2u, Dim2D);

    uint32_t c0 = load_ubo_c(m, ubo, 0);
    uint32_t c1 = load_ubo_c(m, ubo, 1);
    uint32_t c2 = load_ubo_c(m, ubo, 2);
    uint32_t c3 = load_ubo_c(m, ubo, 3);
    uint32_t inv_s = m.shuffle(m.t_v2f32_, c0, c0, {0u, 1u});
    uint32_t isw   = m.extract(m.t_f32_, c0, 0);
    uint32_t ish   = m.extract(m.t_f32_, c0, 1);
    uint32_t jit   = m.shuffle(m.t_v2f32_, c1, c1, {0u, 1u});
    uint32_t cut   = m.extract(m.t_f32_, c1, 2);
    uint32_t sharp = m.extract(m.t_f32_, c1, 3, true);
    uint32_t alpha_base = m.extract(m.t_f32_, c2, 2, true);
    uint32_t gamma = m.extract(m.t_f32_, c2, 3, true);
    uint32_t uvs_raw = m.shuffle(m.t_v2f32_, c3, c3, {0u, 1u});
    uint32_t uvs_ok  = m.binop(SpvOpFOrdGreaterThan, m.t_v2b_, uvs_raw, m.const_v2f32(0.0f, 0.0f));
    uint32_t uv_s    = m.select_val(m.t_v2f32_, uvs_ok, uvs_raw, m.const_v2f32(1.0f, 1.0f));
    uint32_t uv_max  = m.binop(SpvOpFSub, m.t_v2f32_, uv_s,
        m.binop(SpvOpFMul, m.t_v2f32_, m.binop(SpvOpFMul, m.t_v2f32_, inv_s, uv_s), m.const_v2f32(0.5f, 0.5f)));
    uint32_t mv_uvs_raw = m.shuffle(m.t_v2f32_, c3, c3, {2u, 3u});
    uint32_t mv_uvs_ok  = m.binop(SpvOpFOrdGreaterThan, m.t_v2b_, mv_uvs_raw, m.const_v2f32(0.0f, 0.0f));
    uint32_t mv_uv_s    = m.select_val(m.t_v2f32_, mv_uvs_ok, mv_uvs_raw, uv_s);
    uint32_t mv_uv_max  = m.binop(SpvOpFSub, m.t_v2f32_, mv_uv_s,
        m.binop(SpvOpFMul, m.t_v2f32_, m.binop(SpvOpFMul, m.t_v2f32_, inv_s, mv_uv_s), m.const_v2f32(0.5f, 0.5f)));

    uint32_t uv4 = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv  = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t uv_unjit = m.binop(SpvOpFAdd, m.t_v2f32_, uv, jit);
    uint32_t ic  = m.load_var(m.sampled_img_type(Dim2D), s_col);
    uint32_t imv = m.load_var(m.sampled_img_type(Dim2D), s_mvd);
    uint32_t ihs = m.load_var(m.sampled_img_type(Dim2D), s_hst);

    /* Sample current color neighborhood (5-tap cross reused by YCoCg variance clip & adaptive cross sharpen) */
    auto ctap = [&](float ox, float oy) -> uint32_t {
        uint32_t tuv = m.binop(SpvOpFAdd, m.t_v2f32_, uv_unjit, m.make_v2(
            m.binop(SpvOpFMul, m.t_f32_, isw, m.const_f32(ox)),
            m.binop(SpvOpFMul, m.t_f32_, ish, m.const_f32(oy))));
        uint32_t stuv = m.ext(GLSL_NClamp, m.t_v2f32_, {m.binop(SpvOpFMul, m.t_v2f32_, tuv, uv_s), m.const_v2f32(0.0f, 0.0f), uv_max});
        uint32_t v = sample_2d_lod0(m, ic, stuv, true);
        return m.shuffle(m.t_v3f32_, v, v, {0u, 1u, 2u}, true);
    };
    uint32_t cur_c = ctap(0.0f, 0.0f);
    uint32_t cN = ctap(0.0f, -1.0f), cS = ctap(0.0f, 1.0f), cW = ctap(-1.0f, 0.0f), cE = ctap(1.0f, 0.0f);

    uint32_t m1 = m.const_v3f32_splat(0.0f);
    uint32_t m2 = m.const_v3f32_splat(0.0f);
    uint32_t taps5[5] = {cur_c, cN, cS, cW, cE};
    for (int i = 0; i < 5; ++i) {
        uint32_t ycc = rgb_to_ycocg(m, taps5[i], true);
        m1 = m.binop(SpvOpFAdd, m.t_v3f32_, m1, ycc, true);
        m2 = m.binop(SpvOpFAdd, m.t_v3f32_, m2, m.binop(SpvOpFMul, m.t_v3f32_, ycc, ycc, true), true);
    }
    uint32_t inv5 = m.const_f32(0.2f);
    uint32_t mu  = m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, m1, inv5, true);
    uint32_t var = m.ext(GLSL_NMax, m.t_v3f32_, {m.binop(SpvOpFSub, m.t_v3f32_, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, m2, inv5, true),
                                                         m.binop(SpvOpFMul, m.t_v3f32_, mu, mu, true), true),
                                                 m.const_v3f32_splat(0.0f)}, true);
    uint32_t sd  = m.ext(GLSL_Sqrt, m.t_v3f32_, {var}, true);
    uint32_t bmin = m.binop(SpvOpFSub, m.t_v3f32_, mu, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, sd, gamma, true), true);
    uint32_t bmax = m.binop(SpvOpFAdd, m.t_v3f32_, mu, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, sd, gamma, true), true);

    /* Motion-reprojected history sample (strict FP32 UV; scale s_mvd independently by c3.zw / mv_uv_max!) */
    uint32_t mv_uv = m.ext(GLSL_NClamp, m.t_v2f32_, {m.binop(SpvOpFMul, m.t_v2f32_, uv_unjit, mv_uv_s), m.const_v2f32(0.0f, 0.0f), mv_uv_max});
    uint32_t mvd = sample_2d_lod0(m, imv, mv_uv, false);
    uint32_t mv  = m.shuffle(m.t_v2f32_, mvd, mvd, {0u, 1u});
    uint32_t conf = m.extract(m.t_f32_, mvd, 3);
    uint32_t prev_uv = m.binop(SpvOpFAdd, m.t_v2f32_, uv, mv);
    uint32_t puv_c = m.ext(GLSL_NClamp, m.t_v2f32_, {prev_uv, m.const_v2f32(0.0f, 0.0f), m.const_v2f32(1.0f, 1.0f)});
    uint32_t hs_uv = puv_c;
    if (pre_rot == 1u) {        /* ROTATE_90:  phys (u',v') = (1-v, u) */
        uint32_t pu = m.extract(m.t_f32_, puv_c, 0);
        uint32_t pv = m.extract(m.t_f32_, puv_c, 1);
        hs_uv = m.make_v2(m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), pv), pu);
    } else if (pre_rot == 2u) { /* ROTATE_180: phys (u',v') = (1-u, 1-v) */
        hs_uv = m.binop(SpvOpFSub, m.t_v2f32_, m.const_v2f32(1.0f, 1.0f), puv_c);
    } else if (pre_rot == 3u) { /* ROTATE_270: phys (u',v') = (v, 1-u) */
        uint32_t pu = m.extract(m.t_f32_, puv_c, 0);
        uint32_t pv = m.extract(m.t_f32_, puv_c, 1);
        hs_uv = m.make_v2(pv, m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), pu));
    }
    uint32_t hs4 = sample_2d_lod0(m, ihs, hs_uv, true);
    uint32_t hs3 = m.shuffle(m.t_v3f32_, hs4, hs4, {0u, 1u, 2u}, true);
    uint32_t hs_ycc = rgb_to_ycocg(m, hs3, true);
    uint32_t clipped_rgb = ycocg_to_rgb(m, m.ext(GLSL_NClamp, m.t_v3f32_, {hs_ycc, bmin, bmax}, true), true);

    /* Motion-responsive blend factor (drops smoothly during rapid pans & resets on camera cut) */
    uint32_t mv_len = m.binop(SpvOpFAdd, m.t_f32_, m.ext(GLSL_FAbs, m.t_f32_, {m.extract(m.t_f32_, mv, 0)}),
                              m.ext(GLSL_FAbs, m.t_f32_, {m.extract(m.t_f32_, mv, 1)}));
    uint32_t mot_damp = m.ext(GLSL_NClamp, m.t_f32_, {m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), m.binop(SpvOpFMul, m.t_f32_, mv_len, m.const_f32(10.0f))),
                                                      m.const_f32(0.35f), m.const_f32(1.0f)}, true);
    uint32_t valid = m.binop(SpvOpFMul, m.t_f32_, conf, m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), m.ext(GLSL_NClamp, m.t_f32_, {cut, m.const_f32(0.0f), m.const_f32(1.0f)})), true);
    uint32_t blend_a = m.ext(GLSL_NClamp, m.t_f32_, {m.binop(SpvOpFMul, m.t_f32_, alpha_base, m.binop(SpvOpFMul, m.t_f32_, mot_damp, valid, true), true),
                                                     m.const_f32(0.0f), m.const_f32(0.90f)}, true);
    uint32_t unsharp = m.ext(GLSL_NClamp, m.t_v3f32_, {
        m.ext(GLSL_FMix, m.t_v3f32_, {cur_c, clipped_rgb, m.make_v3(blend_a, blend_a, blend_a, true)}, true),
        m.const_v3f32_splat(0.0f), m.const_v3f32_splat(1.0f)}, true);

    /* Unsharpened history -> Location 1 (NEVER feed RCAS ringing into temporal history!) */
    m.store_var(o_hst, m.make_v4(m.extract(m.t_f32_, unsharp, 0, true), m.extract(m.t_f32_, unsharp, 1, true),
                                 m.extract(m.t_f32_, unsharp, 2, true), m.const_f32(1.0f), true));

    /* Adaptive cross sharpening -> Location 0 (display swapchain) */
    uint32_t avg4 = m.binop(SpvOpVectorTimesScalar, m.t_v3f32_,
        m.binop(SpvOpFAdd, m.t_v3f32_, m.binop(SpvOpFAdd, m.t_v3f32_, cN, cS, true), m.binop(SpvOpFAdd, m.t_v3f32_, cW, cE, true), true),
        m.const_f32(0.25f), true);
    uint32_t hp = m.binop(SpvOpFSub, m.t_v3f32_, cur_c, avg4, true);
    uint32_t nmin = m.ext(GLSL_NMin, m.t_v3f32_, {cur_c, m.ext(GLSL_NMin, m.t_v3f32_, {m.ext(GLSL_NMin, m.t_v3f32_, {cN, cS}, true), m.ext(GLSL_NMin, m.t_v3f32_, {cW, cE}, true)}, true)}, true);
    uint32_t nmax = m.ext(GLSL_NMax, m.t_v3f32_, {cur_c, m.ext(GLSL_NMax, m.t_v3f32_, {m.ext(GLSL_NMax, m.t_v3f32_, {cN, cS}, true), m.ext(GLSL_NMax, m.t_v3f32_, {cW, cE}, true)}, true)}, true);
    uint32_t shp = m.ext(GLSL_NClamp, m.t_v3f32_, {m.binop(SpvOpFAdd, m.t_v3f32_, unsharp, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, hp, sharp, true), true),
                                                   nmin, nmax}, true);
    shp = m.ext(GLSL_NClamp, m.t_v3f32_, {shp, m.const_v3f32_splat(0.0f), m.const_v3f32_splat(1.0f)}, true);
    (void)inv_s;
    m.store_var(o_shp, m.make_v4(m.extract(m.t_f32_, shp, 0, true), m.extract(m.t_f32_, shp, 1, true),
                                 m.extract(m.t_f32_, shp, 2, true), m.const_f32(0.0f), true));
    m.finalize(EM_Fragment, out);
}

} /* namespace */

extern "C" int gta4_vk_translate_sm3_to_spv(const uint32_t *bytecode,
                                            uint32_t max_dwords,
                                            int is_ps,
                                            const gta4_vk_spv_options_t *opts,
                                            gta4_vk_shader_info_t *out_info,
                                            char *err_buf,
                                            size_t err_cap) {
    if (!out_info) return -1;
    std::memset(out_info, 0, sizeof(*out_info));

    gta4_vk_spv_options_t eff{};
    eff.ps_allowed_loc_mask = 0xFFFFFFFFu;
    if (opts) eff = *opts;

    ParsedShader ps;
    std::string err;
    if (!parse_bytecode(bytecode, max_dwords, is_ps, ps, err)) {
        if (err_buf && err_cap > 0) std::snprintf(err_buf, err_cap, "%s", err.c_str());
        return -2;
    }

    Sm3SpvCompiler comp(ps, eff);
    std::vector<uint32_t> words;
    uint32_t ubo_vec4s = 0u, stat_total = 0u, stat_fp16 = 0u;
    bool emitted_depth = false;
    if (!comp.compile(words, ubo_vec4s, emitted_depth, stat_total, stat_fp16, err)) {
        if (err_buf && err_cap > 0) std::snprintf(err_buf, err_cap, "%s", err.c_str());
        return -3;
    }

    uint32_t *heap = static_cast<uint32_t *>(std::malloc(words.size() * sizeof(uint32_t)));
    if (!heap) return -4;
    std::memcpy(heap, words.data(), words.size() * sizeof(uint32_t));

    out_info->bytecode_hash64   = ps.hash64;
    out_info->input_mask        = ps.input_mask;
    out_info->output_mask       = ps.output_mask;
    out_info->sampler_mask      = comp.effective_sampler_mask();
    out_info->cube_sampler_mask = ps.cube_sampler_mask;
    out_info->vol_sampler_mask  = ps.vol_sampler_mask;
    out_info->max_const_reg     = ps.max_const_reg;
    out_info->ubo_vec4_count    = ubo_vec4s;
    out_info->vs_out_loc_mask   = ps.vs_out_loc_mask;
    out_info->ps_in_loc_mask    = ps.ps_in_loc_mask;
    out_info->local_vpos_samp_mask = ps.local_vpos_samp_mask;
    std::memcpy(out_info->vpos_uv_scale_reg, ps.vpos_uv_scale_reg, sizeof(ps.vpos_uv_scale_reg));
    std::memcpy(out_info->vpos_uv_scale_cx, ps.vpos_uv_scale_cx, sizeof(ps.vpos_uv_scale_cx));
    std::memcpy(out_info->vpos_uv_scale_cy, ps.vpos_uv_scale_cy, sizeof(ps.vpos_uv_scale_cy));
    std::memcpy(out_info->direct_uv_loc, ps.direct_uv_loc, sizeof(ps.direct_uv_loc));
    out_info->vs_screen_uv_loc_mask = ps.vs_screen_uv_loc_mask;
    out_info->is_ps             = ps.is_ps ? 1 : 0;
    out_info->writes_depth      = ps.writes_depth ? 1 : 0;
    out_info->emitted_depth_out = emitted_depth ? 1 : 0;
    out_info->uses_vpos         = ps.uses_vpos ? 1 : 0;
    out_info->uses_psize        = comp.uses_psize() ? 1 : 0;
    out_info->stat_total_insns  = stat_total;
    out_info->stat_fp16_insns   = stat_fp16;
    out_info->spv_words         = heap;
    out_info->spv_word_count    = static_cast<uint32_t>(words.size());
    return 0;
}

extern "C" int gta4_vk_build_builtin_spv(gta4_vk_builtin_spv_kind_t kind,
                                         uint32_t **out_words,
                                         uint32_t *out_word_count) {
    if (!out_words || !out_word_count) return -1;
    std::vector<uint32_t> words;
    switch (kind) {
        case GTA4_VK_BUILTIN_VS_PASSTHRU_RHW:    build_vs_passthru_rhw(words); break;
        case GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD: build_vs_fullscreen_or_stretch(words, false); break;
        case GTA4_VK_BUILTIN_VS_STRETCH_RECT:    build_vs_fullscreen_or_stretch(words, true); break;
        case GTA4_VK_BUILTIN_FS_BLIT_COPY:       build_fs_blit_copy(words); break;
        case GTA4_VK_BUILTIN_FS_SGSR_V1_5TAP:    build_fs_sgsr_v1_5tap(words); break;
        case GTA4_VK_BUILTIN_FS_NULL:            build_fs_null(words); break;
        case GTA4_VK_BUILTIN_FS_VCOL:            build_fs_vcol(words); break;
        case GTA4_VK_BUILTIN_FS_WHITE:           build_fs_white(words); break;
        case GTA4_VK_BUILTIN_FS_LOCAL_COPY:      build_fs_local_copy(words); break;
        case GTA4_VK_BUILTIN_FS_FSR1_EASU:       build_fs_fsr1_easu(words); break;
        case GTA4_VK_BUILTIN_FS_FSR1_RCAS:       build_fs_fsr1_rcas(words); break;
        case GTA4_VK_BUILTIN_FS_SGSR2_CONVERT:      build_fs_sgsr2_convert(words); break;
        case GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE:      build_fs_sgsr2_upscale(words, 0u); break;
        case GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD_R90:  build_vs_fullscreen_or_stretch(words, false, 1u); break;
        case GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD_R180: build_vs_fullscreen_or_stretch(words, false, 2u); break;
        case GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD_R270: build_vs_fullscreen_or_stretch(words, false, 3u); break;
        case GTA4_VK_BUILTIN_VS_PASSTHRU_RHW_R90:     build_vs_passthru_rhw(words, 1u); break;
        case GTA4_VK_BUILTIN_VS_PASSTHRU_RHW_R180:    build_vs_passthru_rhw(words, 2u); break;
        case GTA4_VK_BUILTIN_VS_PASSTHRU_RHW_R270:    build_vs_passthru_rhw(words, 3u); break;
        case GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE_R90:    build_fs_sgsr2_upscale(words, 1u); break;
        case GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE_R180:   build_fs_sgsr2_upscale(words, 2u); break;
        case GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE_R270:   build_fs_sgsr2_upscale(words, 3u); break;
        default: return -2;
    }
    uint32_t *heap = static_cast<uint32_t *>(std::malloc(words.size() * sizeof(uint32_t)));
    if (!heap) return -3;
    std::memcpy(heap, words.data(), words.size() * sizeof(uint32_t));
    *out_words = heap;
    *out_word_count = static_cast<uint32_t>(words.size());
    return 0;
}

extern "C" void gta4_vk_free_shader_info(gta4_vk_shader_info_t *info) {
    if (!info) return;
    std::free(info->spv_words);
    info->spv_words = nullptr;
    info->spv_word_count = 0u;
}

extern "C" void gta4_vk_free_spv_words(uint32_t *words) {
    std::free(words);
}

extern "C" uint32_t gta4_vk_get_translator_abi(void) {
    return kTranslatorAbi;
}
