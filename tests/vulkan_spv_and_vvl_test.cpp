/*
 * tests/vulkan_spv_and_vvl_test.cpp
 *
 * Phase C (MC.3.1 / D-C4, D-C6, D-C7) macOS host C++20 SPIR-V 1.5 structural
 * verifier, full 2,354 unique BYOG rgxa + 13 built-in shader compilation gate,
 * empirical R32F daytime shadow depth-polarity verifier, non-cancelling Vogel
 * disk bias numerical SPIR-V execution test, SGSRv2 mv_uv_max unclipped test,
 * and 5-site ShadowQuality monotonicity verification.
 */
#include "d3d9_bridge/sm3_ir.h"
#include "d3d9_bridge/vulkan_shader_spv.h"
#include "rage_fixes/rage_fixes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

static constexpr uint32_t kSpvMagic      = 0x07230203u;
static constexpr uint32_t kSpvVersion15  = 0x00010500u;

enum SpvOpCode : uint32_t {
    OpExtInstImport          = 11,
    OpExtInst                = 12,
    OpMemoryModel            = 14,
    OpEntryPoint             = 15,
    OpExecutionMode          = 16,
    OpCapability             = 17,
    OpTypeVoid               = 19,
    OpTypeBool               = 20,
    OpTypeInt                = 21,
    OpTypeFloat              = 22,
    OpTypeVector             = 23,
    OpTypeImage              = 25,
    OpTypeSampledImage       = 27,
    OpTypeArray              = 28,
    OpTypeStruct             = 30,
    OpTypePointer            = 32,
    OpTypeFunction           = 33,
    OpConstantTrue           = 41,
    OpConstantFalse          = 42,
    OpConstant               = 43,
    OpConstantComposite      = 44,
    OpFunction               = 54,
    OpFunctionEnd            = 56,
    OpVariable               = 59,
    OpLoad                   = 61,
    OpStore                  = 62,
    OpAccessChain            = 65,
    OpDecorate               = 71,
    OpMemberDecorate         = 72,
    OpVectorShuffle          = 79,
    OpCompositeConstruct     = 80,
    OpCompositeExtract       = 81,
    OpImageSampleImplicitLod = 87,
    OpImageSampleExplicitLod = 88,
    OpImage                  = 100,
    OpImageQuerySizeLod      = 103,
    OpConvertFToS            = 110,
    OpConvertSToF            = 111,
    OpConvertUToF            = 112,
    OpFNegate                = 127,
    OpIAdd                   = 128,
    OpFAdd                   = 129,
    OpFSub                   = 131,
    OpFMul                   = 133,
    OpFDiv                   = 136,
    OpVectorTimesScalar      = 142,
    OpDot                    = 148,
    OpAny                    = 154,
    OpLogicalOr              = 166,
    OpLogicalAnd             = 167,
    OpLogicalNot             = 168,
    OpSelect                 = 169,
    OpIEqual                 = 170,
    OpINotEqual              = 171,
    OpSLessThan              = 177,
    OpFOrdEqual              = 180,
    OpFOrdNotEqual           = 182,
    OpFOrdLessThan           = 184,
    OpFOrdGreaterThan        = 186,
    OpFOrdLessThanEqual      = 188,
    OpFOrdGreaterThanEqual   = 190,
    OpShiftRightLogical      = 194,
    OpShiftLeftLogical       = 196,
    OpBitwiseAnd             = 199,
    OpLoopMerge              = 246,
    OpSelectionMerge         = 247,
    OpLabel                  = 248,
    OpBranch                 = 249,
    OpBranchConditional      = 250,
    OpKill                   = 252,
    OpReturn                 = 253
};

/* ============================================================================
 * Minimal SHA-1 (for exact 20-byte Spec §4.5 rgxa deduplication)
 * ============================================================================ */
struct Sha1Digest {
    std::array<uint8_t, 20> bytes{};
    bool operator<(const Sha1Digest &o) const { return bytes < o.bytes; }
    bool operator==(const Sha1Digest &o) const { return bytes == o.bytes; }
};

static inline uint32_t rol32(uint32_t v, unsigned s) {
    return (v << s) | (v >> (32u - s));
}

static Sha1Digest compute_sha1(const uint8_t *data, size_t len) {
    uint32_t h0 = 0x67452301u;
    uint32_t h1 = 0xEFCDAB89u;
    uint32_t h2 = 0x98BADCFEu;
    uint32_t h3 = 0x10325476u;
    uint32_t h4 = 0xC3D2E1F0u;

    std::vector<uint8_t> msg(data, data + len);
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) msg.push_back(0x00u);
    uint64_t bit_len = static_cast<uint64_t>(len) * 8ull;
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu));
    }

    uint32_t w[80];
    for (size_t off = 0; off < msg.size(); off += 64u) {
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(msg[off + i * 4]) << 24) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(msg[off + i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1u);
        }
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0u, k = 0u;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            uint32_t temp = rol32(a, 5u) + f + e + k + w[i];
            e = d; d = c; c = rol32(b, 30u); b = a; a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }

    Sha1Digest out;
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out.bytes[i * 4 + 0] = static_cast<uint8_t>((hs[i] >> 24) & 0xFFu);
        out.bytes[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFFu);
        out.bytes[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFFu);
        out.bytes[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFFu);
    }
    return out;
}

/* ============================================================================
 * Structural SPIR-V 1.5 Binary Verifier (OpAccessChain vs OpTypeArray/Struct)
 * ============================================================================ */
enum class SpvTypeKind : uint8_t {
    Unknown = 0,
    Void,
    Bool,
    Int,
    Float,
    Vector,
    Image,
    SampledImage,
    Array,
    Struct,
    Pointer,
    Function
};

struct SpvTypeDesc {
    SpvTypeKind           kind          = SpvTypeKind::Unknown;
    uint32_t              width_or_len  = 0u;
    uint32_t              signedness    = 0u;
    uint32_t              elem_type     = 0u;
    uint32_t              storage_class = 0u;
    std::vector<uint32_t> members;
};

struct SpvConstVal {
    uint32_t type_id = 0u;
    uint32_t raw_u32 = 0u;
};

static bool verify_spv_module(const uint32_t *words,
                              uint32_t word_count,
                              std::string &out_err) {
    if (!words || word_count < 6u) {
        out_err = "SPIR-V module shorter than 6-word header";
        return false;
    }
    if (words[0] != kSpvMagic) {
        out_err = "invalid SPIR-V magic word";
        return false;
    }
    if (words[1] != kSpvVersion15) {
        out_err = "unexpected SPIR-V version (expected 1.5)";
        return false;
    }
    const uint32_t bound = words[3];
    if (bound <= 1u || bound > 1048576u) {
        out_err = "invalid SPIR-V ID bound";
        return false;
    }
    if (words[4] != 0u) {
        out_err = "non-zero reserved SPIR-V header word[4]";
        return false;
    }

    std::unordered_map<uint32_t, SpvTypeDesc> types;
    std::unordered_map<uint32_t, SpvConstVal> consts;
    std::unordered_map<uint32_t, uint32_t>    val_types;
    std::unordered_set<uint32_t>              defined_ids;

    bool has_shader_cap   = false;
    bool has_mem_model    = false;
    bool has_entry_point  = false;
    bool in_function      = false;
    bool in_block         = false;
    uint32_t func_count   = 0u;

    auto define_id = [&](uint32_t id, uint32_t ty_id, const char *ctx) -> bool {
        if (id == 0u || id >= bound) {
            out_err = std::string(ctx) + ": SSA ID out of bound";
            return false;
        }
        if (!defined_ids.insert(id).second) {
            out_err = std::string(ctx) + ": duplicate SSA ID definition";
            return false;
        }
        if (ty_id != 0u) val_types[id] = ty_id;
        return true;
    };

    uint32_t pos = 5u;
    while (pos < word_count) {
        const uint32_t w0 = words[pos];
        const uint32_t op = w0 & 0xFFFFu;
        const uint32_t wc = w0 >> 16u;
        if (wc == 0u || pos + wc > word_count) {
            out_err = "truncated or zero-length SPIR-V instruction";
            return false;
        }
        const uint32_t * args = words + pos + 1u;
        const uint32_t   narg = wc - 1u;

        switch (op) {
            case OpCapability:
                if (narg != 1u) { out_err = "OpCapability arity"; return false; }
                if (args[0] == 1u) has_shader_cap = true;
                break;
            case OpExtInstImport:
                if (narg < 2u || !define_id(args[0], 0u, "OpExtInstImport")) return false;
                break;
            case OpMemoryModel:
                if (narg != 2u) { out_err = "OpMemoryModel arity"; return false; }
                has_mem_model = true;
                break;
            case OpEntryPoint:
                if (narg < 3u) { out_err = "OpEntryPoint arity"; return false; }
                has_entry_point = true;
                break;
            case OpTypeVoid:
                if (narg != 1u || !define_id(args[0], 0u, "OpTypeVoid")) return false;
                types[args[0]] = SpvTypeDesc{SpvTypeKind::Void, 0u, 0u, 0u, 0u, {}};
                break;
            case OpTypeBool:
                if (narg != 1u || !define_id(args[0], 0u, "OpTypeBool")) return false;
                types[args[0]] = SpvTypeDesc{SpvTypeKind::Bool, 1u, 0u, 0u, 0u, {}};
                break;
            case OpTypeInt:
                if (narg != 3u || !define_id(args[0], 0u, "OpTypeInt")) return false;
                types[args[0]] = SpvTypeDesc{SpvTypeKind::Int, args[1], args[2], 0u, 0u, {}};
                break;
            case OpTypeFloat:
                if (narg != 2u || !define_id(args[0], 0u, "OpTypeFloat")) return false;
                if (args[1] == 16u) {
                    out_err = "FORBIDDEN_FP16_STORAGE_TYPE: OpTypeFloat 16 forbidden on Adreno 840";
                    return false;
                }
                if (args[1] != 32u) {
                    out_err = "unexpected OpTypeFloat bit width";
                    return false;
                }
                types[args[0]] = SpvTypeDesc{SpvTypeKind::Float, args[1], 0u, 0u, 0u, {}};
                break;
            case OpTypeVector:
                if (narg != 3u || !define_id(args[0], 0u, "OpTypeVector")) return false;
                if (args[2] < 2u || args[2] > 4u || types.find(args[1]) == types.end()) {
                    out_err = "invalid OpTypeVector component/count";
                    return false;
                }
                types[args[0]] = SpvTypeDesc{SpvTypeKind::Vector, args[2], 0u, args[1], 0u, {}};
                break;
            case OpTypeImage:
                if (narg < 8u || !define_id(args[0], 0u, "OpTypeImage")) return false;
                types[args[0]] = SpvTypeDesc{SpvTypeKind::Image, 0u, 0u, args[1], 0u, {}};
                break;
            case OpTypeSampledImage:
                if (narg != 2u || !define_id(args[0], 0u, "OpTypeSampledImage")) return false;
                types[args[0]] = SpvTypeDesc{SpvTypeKind::SampledImage, 0u, 0u, args[1], 0u, {}};
                break;
            case OpTypeArray: {
                if (narg != 3u || !define_id(args[0], 0u, "OpTypeArray")) return false;
                auto cit = consts.find(args[2]);
                if (types.find(args[1]) == types.end() || cit == consts.end()) {
                    out_err = "OpTypeArray missing element type or length constant";
                    return false;
                }
                auto ltit = types.find(cit->second.type_id);
                if (ltit == types.end() || ltit->second.kind != SpvTypeKind::Int) {
                    out_err = "OpTypeArray length constant is not OpTypeInt";
                    return false;
                }
                const int64_t len = (ltit->second.signedness != 0u)
                    ? static_cast<int64_t>(static_cast<int32_t>(cit->second.raw_u32))
                    : static_cast<int64_t>(cit->second.raw_u32);
                if (len <= 0) {
                    out_err = "OpTypeArray length <= 0";
                    return false;
                }
                types[args[0]] = SpvTypeDesc{SpvTypeKind::Array, static_cast<uint32_t>(len), 0u, args[1], 0u, {}};
                break;
            }
            case OpTypeStruct: {
                if (narg < 1u || !define_id(args[0], 0u, "OpTypeStruct")) return false;
                SpvTypeDesc st{SpvTypeKind::Struct, static_cast<uint32_t>(narg - 1u), 0u, 0u, 0u, {}};
                for (uint32_t m = 1u; m < narg; ++m) {
                    if (types.find(args[m]) == types.end()) {
                        out_err = "OpTypeStruct references undefined member type";
                        return false;
                    }
                    st.members.push_back(args[m]);
                }
                types[args[0]] = std::move(st);
                break;
            }
            case OpTypePointer:
                if (narg != 3u || !define_id(args[0], 0u, "OpTypePointer")) return false;
                if (types.find(args[2]) == types.end()) {
                    out_err = "OpTypePointer references undefined pointee type";
                    return false;
                }
                types[args[0]] = SpvTypeDesc{SpvTypeKind::Pointer, 0u, 0u, args[2], args[1], {}};
                break;
            case OpTypeFunction:
                if (narg < 2u || !define_id(args[0], 0u, "OpTypeFunction")) return false;
                types[args[0]] = SpvTypeDesc{SpvTypeKind::Function, 0u, 0u, args[1], 0u, {}};
                break;
            case OpConstantTrue:
            case OpConstantFalse:
                if (narg != 2u || !define_id(args[1], args[0], "OpConstantBool")) return false;
                consts[args[1]] = SpvConstVal{args[0], (op == OpConstantTrue) ? 1u : 0u};
                break;
            case OpConstant:
                if (narg != 3u || !define_id(args[1], args[0], "OpConstant")) return false;
                consts[args[1]] = SpvConstVal{args[0], args[2]};
                break;
            case OpConstantComposite:
                if (narg < 2u || !define_id(args[1], args[0], "OpConstantComposite")) return false;
                break;
            case OpVariable: {
                if (narg < 3u || !define_id(args[1], args[0], "OpVariable")) return false;
                auto pit = types.find(args[0]);
                if (pit == types.end() || pit->second.kind != SpvTypeKind::Pointer) {
                    out_err = "OpVariable result type is not OpTypePointer";
                    return false;
                }
                if (pit->second.storage_class != args[2]) {
                    out_err = "OpVariable storage class mismatch with OpTypePointer";
                    return false;
                }
                break;
            }
            case OpFunction:
                if (narg != 4u || in_function || !define_id(args[1], args[0], "OpFunction")) return false;
                in_function = true;
                in_block = false;
                ++func_count;
                break;
            case OpFunctionEnd:
                if (narg != 0u || !in_function || in_block) {
                    out_err = "OpFunctionEnd with unterminated block or outside function";
                    return false;
                }
                in_function = false;
                break;
            case OpLabel:
                if (narg != 1u || !in_function || in_block || !define_id(args[0], 0u, "OpLabel")) {
                    if (out_err.empty()) out_err = "OpLabel inside open block or outside function";
                    return false;
                }
                in_block = true;
                break;
            case OpBranch:
            case OpBranchConditional:
            case OpKill:
            case OpReturn:
                if (!in_function || !in_block) {
                    out_err = "terminator outside basic block";
                    return false;
                }
                in_block = false;
                break;
            case OpAccessChain: {
                if (narg < 3u || !in_block || !define_id(args[1], args[0], "OpAccessChain")) return false;
                auto res_pit = types.find(args[0]);
                if (res_pit == types.end() || res_pit->second.kind != SpvTypeKind::Pointer) {
                    out_err = "OpAccessChain result type is not OpTypePointer";
                    return false;
                }
                auto base_vit = val_types.find(args[2]);
                if (base_vit == val_types.end()) {
                    out_err = "OpAccessChain base ID has unknown type";
                    return false;
                }
                auto base_pit = types.find(base_vit->second);
                if (base_pit == types.end() || base_pit->second.kind != SpvTypeKind::Pointer) {
                    out_err = "OpAccessChain base ID is not a pointer";
                    return false;
                }
                if (res_pit->second.storage_class != base_pit->second.storage_class) {
                    out_err = "OpAccessChain storage class mismatch";
                    return false;
                }
                uint32_t cur_ty = base_pit->second.elem_type;
                for (uint32_t k = 3u; k < narg; ++k) {
                    const uint32_t idx_id = args[k];
                    if (defined_ids.find(idx_id) == defined_ids.end()) {
                        out_err = "OpAccessChain uses undefined index ID";
                        return false;
                    }
                    auto ctit = types.find(cur_ty);
                    if (ctit == types.end()) {
                        out_err = "OpAccessChain dereferences unknown composite type";
                        return false;
                    }
                    const SpvTypeDesc &td = ctit->second;
                    auto cit = consts.find(idx_id);
                    bool has_const_idx = false;
                    int64_t idx_val = 0;
                    if (cit != consts.end()) {
                        auto it_ty = types.find(cit->second.type_id);
                        if (it_ty == types.end() || it_ty->second.kind != SpvTypeKind::Int) {
                            out_err = "OpAccessChain constant index is not OpTypeInt";
                            return false;
                        }
                        has_const_idx = true;
                        idx_val = (it_ty->second.signedness != 0u)
                            ? static_cast<int64_t>(static_cast<int32_t>(cit->second.raw_u32))
                            : static_cast<int64_t>(cit->second.raw_u32);
                    }

                    if (td.kind == SpvTypeKind::Struct) {
                        if (!has_const_idx) {
                            out_err = "OpAccessChain into OpTypeStruct must use OpConstant integer";
                            return false;
                        }
                        if (idx_val < 0 || static_cast<size_t>(idx_val) >= td.members.size()) {
                            out_err = "OOB_STRUCT_MEMBER: OpAccessChain index " + std::to_string(idx_val) +
                                      " out of bounds for OpTypeStruct member count " +
                                      std::to_string(td.members.size());
                            return false;
                        }
                        cur_ty = td.members[static_cast<size_t>(idx_val)];
                    } else if (td.kind == SpvTypeKind::Array) {
                        if (has_const_idx &&
                            (idx_val < 0 || idx_val >= static_cast<int64_t>(td.width_or_len))) {
                            out_err = "OOB_ARRAY_ACCESS: OpAccessChain index " + std::to_string(idx_val) +
                                      " out of bounds for OpTypeArray length " +
                                      std::to_string(td.width_or_len);
                            return false;
                        }
                        cur_ty = td.elem_type;
                    } else if (td.kind == SpvTypeKind::Vector) {
                        if (has_const_idx &&
                            (idx_val < 0 || idx_val >= static_cast<int64_t>(td.width_or_len))) {
                            out_err = "OOB_VECTOR_ACCESS: OpAccessChain index out of bounds";
                            return false;
                        }
                        cur_ty = td.elem_type;
                    } else {
                        out_err = "OpAccessChain cannot index non-composite type";
                        return false;
                    }
                }
                if (cur_ty != res_pit->second.elem_type) {
                    out_err = "OpAccessChain final pointee type mismatch";
                    return false;
                }
                break;
            }
            case OpStore:
            case OpDecorate:
            case OpMemberDecorate:
            case OpExecutionMode:
            case OpLoopMerge:
            case OpSelectionMerge:
                break;
            default:
                /* Remaining instructions in our SPIR-V subset carry (result_type, result_id, ...). */
                if (narg >= 2u) {
                    if (types.find(args[0]) == types.end()) {
                        out_err = "instruction opcode " + std::to_string(op) + " uses undefined result type";
                        return false;
                    }
                    if (!define_id(args[1], args[0], "ALU/Sample")) return false;
                }
                break;
        }
        pos += wc;
    }

    if (!has_shader_cap || !has_mem_model || !has_entry_point || in_function || func_count == 0u) {
        out_err = "incomplete SPIR-V module (missing capability/memory-model/entry-point/function-end)";
        return false;
    }
    return true;
}

/* ============================================================================
 * Lightweight Straight-Line SPIR-V Numerical Interpreter
 * Executes actual emitted SPIR-V binaries to verify SGSRv2 mv_uv_max unclipped
 * UV coordinates and R32F Vogel disk non-cancelling radial depth bias.
 * ============================================================================ */
struct SpvSimValue {
    float    f[4]{0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t u[4]{0u, 0u, 0u, 0u};
};

struct SpvSampleEvent {
    uint32_t set     = 0u;
    uint32_t binding = 0u;
    float    uv[2]{0.0f, 0.0f};
};

struct SpvSimEnv {
    std::map<uint32_t, std::array<float, 4>>                 inputs_by_loc;
    std::array<float, 4>                                     frag_coord{10.5f, 20.5f, 0.5f, 1.0f};
    std::vector<std::array<float, 4>>                        ubo_f;
    std::array<uint32_t, 18>                                 push_words{};
    std::map<uint32_t, std::array<float, 4>>                 sampler_texel_by_binding;
    std::map<uint32_t, std::pair<int32_t, int32_t>>          sampler_size_by_binding;
    std::map<uint32_t, std::array<float, 4>>                 outputs_by_loc;
    std::vector<SpvSampleEvent>                              samples;
};

static bool eval_spv_straight_line(const uint32_t *words, uint32_t word_count, SpvSimEnv &env) {
    struct VarMeta {
        uint32_t storage = 0u;
        uint32_t set     = 0u;
        uint32_t binding = 0u;
        uint32_t loc     = 0xFFFFFFFFu;
        uint32_t builtin = 0xFFFFFFFFu;
    };
    struct PtrVal {
        uint32_t base_var = 0u;
        int32_t  idx0     = -1;
        int32_t  idx1     = -1;
    };

    std::unordered_map<uint32_t, VarMeta>      var_meta;
    std::unordered_map<uint32_t, SpvSimValue>  vals;
    std::unordered_map<uint32_t, SpvSimValue>  func_vars;
    std::unordered_map<uint32_t, PtrVal>       ptrs;
    std::unordered_map<uint32_t, SpvTypeDesc>  types;
    std::unordered_map<uint32_t, uint32_t>     samp_to_binding;

    /* Pass 1: collect decorations */
    for (uint32_t pos = 5u; pos < word_count;) {
        uint32_t op = words[pos] & 0xFFFFu;
        uint32_t wc = words[pos] >> 16u;
        if (wc == 0u || pos + wc > word_count) return false;
        const uint32_t *a = words + pos + 1u;
        if (op == OpDecorate && wc >= 4u) {
            auto &m = var_meta[a[0]];
            if (a[1] == 34u) m.set = a[2];          /* DescriptorSet */
            else if (a[1] == 33u) m.binding = a[2]; /* Binding */
            else if (a[1] == 30u) m.loc = a[2];     /* Location */
            else if (a[1] == 11u) m.builtin = a[2]; /* BuiltIn */
        }
        pos += wc;
    }

    auto b2f = [](uint32_t u) -> float {
        float f = 0.0f;
        std::memcpy(&f, &u, 4u);
        return f;
    };
    auto f2b = [](float f) -> uint32_t {
        uint32_t u = 0u;
        std::memcpy(&u, &f, 4u);
        return u;
    };

    /* Pass 2: execute straight-line instructions */
    for (uint32_t pos = 5u; pos < word_count;) {
        const uint32_t op = words[pos] & 0xFFFFu;
        const uint32_t wc = words[pos] >> 16u;
        const uint32_t *a = words + pos + 1u;
        const uint32_t  n = wc - 1u;
        pos += wc;

        switch (op) {
            case OpTypeInt:
                types[a[0]] = SpvTypeDesc{SpvTypeKind::Int, a[1], a[2], 0u, 0u, {}};
                break;
            case OpTypeFloat:
                types[a[0]] = SpvTypeDesc{SpvTypeKind::Float, a[1], 0u, 0u, 0u, {}};
                break;
            case OpTypeBool:
                types[a[0]] = SpvTypeDesc{SpvTypeKind::Bool, 1u, 0u, 0u, 0u, {}};
                break;
            case OpTypeVector:
                types[a[0]] = SpvTypeDesc{SpvTypeKind::Vector, a[2], 0u, a[1], 0u, {}};
                break;
            case OpConstantTrue:
            case OpConstantFalse: {
                SpvSimValue v{};
                v.u[0] = (op == OpConstantTrue) ? 1u : 0u;
                v.f[0] = v.u[0] ? 1.0f : 0.0f;
                vals[a[1]] = v;
                break;
            }
            case OpConstant: {
                SpvSimValue v{};
                v.u[0] = a[2];
                v.f[0] = b2f(a[2]);
                vals[a[1]] = v;
                break;
            }
            case OpConstantComposite: {
                SpvSimValue v{};
                for (uint32_t i = 0u; i + 2u < n + 0u && i < 4u; ++i) {
                    v.f[i] = vals[a[2u + i]].f[0];
                    v.u[i] = vals[a[2u + i]].u[0];
                }
                vals[a[1]] = v;
                break;
            }
            case OpVariable: {
                auto &m = var_meta[a[1]];
                m.storage = a[2];
                ptrs[a[1]] = PtrVal{a[1], -1, -1};
                if (a[2] == 7u && n >= 4u) { /* Function var with initializer */
                    func_vars[a[1]] = vals[a[3]];
                }
                break;
            }
            case OpAccessChain: {
                PtrVal pv = ptrs[a[2]];
                if (n >= 4u) pv.idx0 = static_cast<int32_t>(vals[a[3]].u[0]);
                if (n >= 5u) pv.idx1 = static_cast<int32_t>(vals[a[4]].u[0]);
                ptrs[a[1]] = pv;
                break;
            }
            case OpLoad: {
                const uint32_t src_id = a[2];
                const PtrVal pv = ptrs[src_id];
                const VarMeta &vm = var_meta[pv.base_var];
                SpvSimValue out{};
                if (vm.storage == 1u) { /* Input */
                    if (vm.builtin == 15u) { /* FragCoord */
                        for (int c = 0; c < 4; ++c) { out.f[c] = env.frag_coord[c]; out.u[c] = f2b(out.f[c]); }
                    } else {
                        auto it = env.inputs_by_loc.find(vm.loc);
                        if (it != env.inputs_by_loc.end()) {
                            for (int c = 0; c < 4; ++c) { out.f[c] = it->second[c]; out.u[c] = f2b(out.f[c]); }
                        }
                    }
                } else if (vm.storage == 2u) { /* Uniform UBO */
                    if (pv.idx0 == 0 && pv.idx1 >= 0 && static_cast<size_t>(pv.idx1) < env.ubo_f.size()) {
                        for (int c = 0; c < 4; ++c) {
                            out.f[c] = env.ubo_f[static_cast<size_t>(pv.idx1)][c];
                            out.u[c] = f2b(out.f[c]);
                        }
                    }
                } else if (vm.storage == 9u) { /* PushConstant */
                    static const uint32_t kPcWordOff[14] = {0, 2, 3, 4, 6, 7, 8, 9, 10, 12, 13, 14, 15, 16};
                    if (pv.idx0 >= 0 && pv.idx0 < 14) {
                        uint32_t wo = kPcWordOff[pv.idx0];
                        for (uint32_t c = 0; c < 2u && wo + c < env.push_words.size(); ++c) {
                            out.u[c] = env.push_words[wo + c];
                            out.f[c] = b2f(out.u[c]);
                        }
                    }
                } else if (vm.storage == 0u) { /* UniformConstant sampler */
                    samp_to_binding[a[1]] = vm.binding;
                } else if (vm.storage == 7u) { /* Function */
                    out = func_vars[pv.base_var];
                }
                vals[a[1]] = out;
                break;
            }
            case OpStore: {
                const PtrVal pv = ptrs[a[0]];
                const VarMeta &vm = var_meta[pv.base_var];
                const SpvSimValue &sv = vals[a[1]];
                if (vm.storage == 7u) {
                    func_vars[pv.base_var] = sv;
                } else if (vm.storage == 3u && vm.loc != 0xFFFFFFFFu) {
                    env.outputs_by_loc[vm.loc] = {sv.f[0], sv.f[1], sv.f[2], sv.f[3]};
                }
                break;
            }
            case OpImage: {
                samp_to_binding[a[1]] = samp_to_binding[a[2]];
                break;
            }
            case OpImageQuerySizeLod: {
                uint32_t bind = samp_to_binding[a[2]];
                auto it = env.sampler_size_by_binding.find(bind);
                int32_t sx = (it != env.sampler_size_by_binding.end()) ? it->second.first : 1024;
                int32_t sy = (it != env.sampler_size_by_binding.end()) ? it->second.second : 1024;
                SpvSimValue out{};
                out.u[0] = static_cast<uint32_t>(sx);
                out.u[1] = static_cast<uint32_t>(sy);
                vals[a[1]] = out;
                break;
            }
            case OpImageSampleImplicitLod:
            case OpImageSampleExplicitLod: {
                uint32_t bind = samp_to_binding[a[2]];
                const SpvSimValue &uv = vals[a[3]];
                env.samples.push_back(SpvSampleEvent{1u, bind, {uv.f[0], uv.f[1]}});
                SpvSimValue out{};
                auto it = env.sampler_texel_by_binding.find(bind);
                if (it != env.sampler_texel_by_binding.end()) {
                    for (int c = 0; c < 4; ++c) { out.f[c] = it->second[c]; out.u[c] = f2b(out.f[c]); }
                }
                vals[a[1]] = out;
                break;
            }
            case OpCompositeExtract: {
                const SpvSimValue &sv = vals[a[2]];
                uint32_t lane = (n >= 4u && a[3] < 4u) ? a[3] : 0u;
                SpvSimValue out{};
                out.f[0] = sv.f[lane];
                out.u[0] = sv.u[lane];
                vals[a[1]] = out;
                break;
            }
            case OpCompositeConstruct: {
                SpvSimValue out{};
                for (uint32_t c = 0u; c + 2u < n && c < 4u; ++c) {
                    out.f[c] = vals[a[2u + c]].f[0];
                    out.u[c] = vals[a[2u + c]].u[0];
                }
                vals[a[1]] = out;
                break;
            }
            case OpVectorShuffle: {
                const SpvSimValue &v0 = vals[a[2]];
                const SpvSimValue &v1 = vals[a[3]];
                uint32_t vlen = (types[a[2]].kind == SpvTypeKind::Vector) ? types[a[2]].width_or_len : 4u;
                SpvSimValue out{};
                for (uint32_t c = 0u; c + 4u < n && c < 4u; ++c) {
                    uint32_t idx = a[4u + c];
                    if (idx < vlen) { out.f[c] = v0.f[idx]; out.u[c] = v0.u[idx]; }
                    else if (idx - vlen < 4u) { out.f[c] = v1.f[idx - vlen]; out.u[c] = v1.u[idx - vlen]; }
                }
                vals[a[1]] = out;
                break;
            }
            case OpConvertSToF: {
                const SpvSimValue &sv = vals[a[2]];
                uint32_t cnt = (types[a[0]].kind == SpvTypeKind::Vector) ? types[a[0]].width_or_len : 1u;
                SpvSimValue out{};
                for (uint32_t c = 0u; c < cnt; ++c) {
                    out.f[c] = static_cast<float>(static_cast<int32_t>(sv.u[c]));
                    out.u[c] = f2b(out.f[c]);
                }
                vals[a[1]] = out;
                break;
            }
            case OpConvertUToF: {
                const SpvSimValue &sv = vals[a[2]];
                uint32_t cnt = (types[a[0]].kind == SpvTypeKind::Vector) ? types[a[0]].width_or_len : 1u;
                SpvSimValue out{};
                for (uint32_t c = 0u; c < cnt; ++c) {
                    out.f[c] = static_cast<float>(sv.u[c]);
                    out.u[c] = f2b(out.f[c]);
                }
                vals[a[1]] = out;
                break;
            }
            case OpFNegate: {
                const SpvSimValue &sv = vals[a[2]];
                uint32_t cnt = (types[a[0]].kind == SpvTypeKind::Vector) ? types[a[0]].width_or_len : 1u;
                SpvSimValue out{};
                for (uint32_t c = 0u; c < cnt; ++c) { out.f[c] = -sv.f[c]; out.u[c] = f2b(out.f[c]); }
                vals[a[1]] = out;
                break;
            }
            case OpFAdd:
            case OpFSub:
            case OpFMul:
            case OpFDiv: {
                const SpvSimValue &x = vals[a[2]], &y = vals[a[3]];
                uint32_t cnt = (types[a[0]].kind == SpvTypeKind::Vector) ? types[a[0]].width_or_len : 1u;
                SpvSimValue out{};
                for (uint32_t c = 0u; c < cnt; ++c) {
                    float r = (op == OpFAdd) ? (x.f[c] + y.f[c])
                            : (op == OpFSub) ? (x.f[c] - y.f[c])
                            : (op == OpFMul) ? (x.f[c] * y.f[c])
                                             : (x.f[c] / y.f[c]);
                    out.f[c] = r;
                    out.u[c] = f2b(r);
                }
                vals[a[1]] = out;
                break;
            }
            case OpVectorTimesScalar: {
                const SpvSimValue &x = vals[a[2]], &s = vals[a[3]];
                uint32_t cnt = (types[a[0]].kind == SpvTypeKind::Vector) ? types[a[0]].width_or_len : 1u;
                SpvSimValue out{};
                for (uint32_t c = 0u; c < cnt; ++c) { out.f[c] = x.f[c] * s.f[0]; out.u[c] = f2b(out.f[c]); }
                vals[a[1]] = out;
                break;
            }
            case OpDot: {
                const SpvSimValue &x = vals[a[2]], &y = vals[a[3]];
                uint32_t cnt = (types[a[0]].kind == SpvTypeKind::Vector) ? types[a[0]].width_or_len : 4u;
                /* Determine vector length from operand type if tracked via composite */
                uint32_t vcnt = 4u;
                for (uint32_t p2 = 5u; p2 < word_count;) {
                    uint32_t o2 = words[p2] & 0xFFFFu, w2 = words[p2] >> 16u;
                    if (w2 >= 3u && words[p2 + 2u] == a[2] && o2 != OpVariable && o2 != OpConstant) {
                        auto it = types.find(words[p2 + 1u]);
                        if (it != types.end() && it->second.kind == SpvTypeKind::Vector) vcnt = it->second.width_or_len;
                        break;
                    }
                    if (o2 == OpConstantComposite && words[p2 + 2u] == a[2]) {
                        auto it = types.find(words[p2 + 1u]);
                        if (it != types.end() && it->second.kind == SpvTypeKind::Vector) vcnt = it->second.width_or_len;
                        break;
                    }
                    p2 += w2;
                }
                (void)cnt;
                float sum = 0.0f;
                for (uint32_t c = 0u; c < vcnt; ++c) sum += x.f[c] * y.f[c];
                SpvSimValue out{};
                out.f[0] = sum;
                out.u[0] = f2b(sum);
                vals[a[1]] = out;
                break;
            }
            case OpShiftRightLogical:
            case OpShiftLeftLogical:
            case OpBitwiseAnd:
            case OpIAdd: {
                const SpvSimValue &x = vals[a[2]], &y = vals[a[3]];
                SpvSimValue out{};
                out.u[0] = (op == OpShiftRightLogical) ? (x.u[0] >> y.u[0])
                         : (op == OpShiftLeftLogical)  ? (x.u[0] << y.u[0])
                         : (op == OpBitwiseAnd)        ? (x.u[0] & y.u[0])
                                                       : (x.u[0] + y.u[0]);
                vals[a[1]] = out;
                break;
            }
            case OpIEqual:
            case OpINotEqual: {
                const SpvSimValue &x = vals[a[2]], &y = vals[a[3]];
                SpvSimValue out{};
                out.u[0] = ((op == OpIEqual) ? (x.u[0] == y.u[0]) : (x.u[0] != y.u[0])) ? 1u : 0u;
                vals[a[1]] = out;
                break;
            }
            case OpFOrdEqual:
            case OpFOrdNotEqual:
            case OpFOrdLessThan:
            case OpFOrdGreaterThan:
            case OpFOrdLessThanEqual:
            case OpFOrdGreaterThanEqual: {
                const SpvSimValue &x = vals[a[2]], &y = vals[a[3]];
                uint32_t cnt = (types[a[0]].kind == SpvTypeKind::Vector) ? types[a[0]].width_or_len : 1u;
                SpvSimValue out{};
                for (uint32_t c = 0u; c < cnt; ++c) {
                    bool b = (op == OpFOrdEqual)            ? (x.f[c] == y.f[c])
                           : (op == OpFOrdNotEqual)         ? (x.f[c] != y.f[c])
                           : (op == OpFOrdLessThan)         ? (x.f[c] <  y.f[c])
                           : (op == OpFOrdGreaterThan)      ? (x.f[c] >  y.f[c])
                           : (op == OpFOrdLessThanEqual)    ? (x.f[c] <= y.f[c])
                                                            : (x.f[c] >= y.f[c]);
                    out.u[c] = b ? 1u : 0u;
                }
                vals[a[1]] = out;
                break;
            }
            case OpLogicalAnd:
            case OpLogicalOr: {
                const SpvSimValue &x = vals[a[2]], &y = vals[a[3]];
                SpvSimValue out{};
                out.u[0] = ((op == OpLogicalAnd) ? (x.u[0] && y.u[0]) : (x.u[0] || y.u[0])) ? 1u : 0u;
                vals[a[1]] = out;
                break;
            }
            case OpLogicalNot: {
                SpvSimValue out{};
                out.u[0] = vals[a[2]].u[0] ? 0u : 1u;
                vals[a[1]] = out;
                break;
            }
            case OpSelect: {
                const SpvSimValue &cond = vals[a[2]], &tv = vals[a[3]], &fv = vals[a[4]];
                uint32_t cnt = (types[a[0]].kind == SpvTypeKind::Vector) ? types[a[0]].width_or_len : 1u;
                bool vec_cond = false;
                for (uint32_t p2 = 5u; p2 < word_count;) {
                    uint32_t w2 = words[p2] >> 16u;
                    if (w2 >= 3u && words[p2 + 2u] == a[2]) {
                        auto it = types.find(words[p2 + 1u]);
                        if (it != types.end() && it->second.kind == SpvTypeKind::Vector) vec_cond = true;
                        break;
                    }
                    p2 += w2;
                }
                SpvSimValue out{};
                for (uint32_t c = 0u; c < cnt; ++c) {
                    bool pick = (vec_cond ? cond.u[c] : cond.u[0]) != 0u;
                    out.f[c] = pick ? tv.f[c] : fv.f[c];
                    out.u[c] = pick ? tv.u[c] : fv.u[c];
                }
                vals[a[1]] = out;
                break;
            }
            case OpExtInst: {
                const uint32_t gop = a[3];
                uint32_t cnt = (types[a[0]].kind == SpvTypeKind::Vector) ? types[a[0]].width_or_len : 1u;
                SpvSimValue out{};
                const SpvSimValue &x = vals[a[4]];
                const SpvSimValue y = (n >= 6u) ? vals[a[5]] : SpvSimValue{};
                const SpvSimValue z = (n >= 7u) ? vals[a[6]] : SpvSimValue{};
                for (uint32_t c = 0u; c < cnt; ++c) {
                    float r = 0.0f;
                    switch (gop) {
                        case 4u:  r = std::fabs(x.f[c]); break;                          /* FAbs */
                        case 8u:  r = std::floor(x.f[c]); break;                         /* Floor */
                        case 10u: r = x.f[c] - std::floor(x.f[c]); break;                /* Fract */
                        case 13u: r = std::sin(x.f[c]); break;                           /* Sin */
                        case 14u: r = std::cos(x.f[c]); break;                           /* Cos */
                        case 31u: r = std::sqrt(std::max(0.0f, x.f[c])); break;          /* Sqrt */
                        case 32u: r = 1.0f / std::sqrt(std::max(1e-38f, x.f[c])); break; /* InverseSqrt */
                        case 37u:
                        case 79u: r = std::fmin(x.f[c], y.f[c]); break;                  /* FMin / NMin */
                        case 40u:
                        case 80u: r = std::fmax(x.f[c], y.f[c]); break;                  /* FMax / NMax */
                        case 43u:
                        case 81u: r = std::fmin(std::fmax(x.f[c], y.f[c]), z.f[c]); break;/* FClamp / NClamp */
                        case 46u: r = x.f[c] * (1.0f - z.f[c]) + y.f[c] * z.f[c]; break; /* FMix */
                        case 50u: r = x.f[c] * y.f[c] + z.f[c]; break;                   /* Fma */
                        default:  r = x.f[c]; break;
                    }
                    out.f[c] = r;
                    out.u[c] = f2b(r);
                }
                vals[a[1]] = out;
                break;
            }
            default:
                break;
        }
    }
    return true;
}

/* ============================================================================
 * BYOG rgxa (.fxc) Loader
 * ============================================================================ */
struct RgxaShaderEntry {
    std::string           file_name;
    int                   stage      = 0; /* 0 = VS, 1 = PS */
    uint32_t              ord_in_stg = 0u;
    std::vector<uint32_t> dwords;
    Sha1Digest            sha1;
};

static bool read_file_bytes(const std::string &path, std::vector<uint8_t> &out) {
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz < 6L || sz > 32L * 1024L * 1024L) {
        std::fclose(fp);
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    size_t got = std::fread(out.data(), 1u, out.size(), fp);
    std::fclose(fp);
    return got == out.size();
}

static bool parse_rgxa_file(const std::string &path,
                            const std::string &fname,
                            std::vector<RgxaShaderEntry> &out,
                            std::string &err) {
    std::vector<uint8_t> data;
    if (!read_file_bytes(path, data)) {
        err = "unable to read " + path;
        return false;
    }
    if (data.size() < 6u || std::memcmp(data.data(), "rgxa", 4u) != 0) {
        err = "missing rgxa magic in " + path;
        return false;
    }
    size_t p = 4u;
    for (int stage = 0; stage < 2; ++stage) {
        if (p >= data.size()) {
            err = "truncated stage count in " + path;
            return false;
        }
        const uint8_t cnt = data[p++];
        for (uint8_t k = 0; k < cnt; ++k) {
            if (p >= data.size()) { err = "truncated var count"; return false; }
            const uint8_t nvars = data[p++];
            for (uint8_t v = 0; v < nvars; ++v) {
                if (p + 5u > data.size()) { err = "truncated var hdr"; return false; }
                p += 4u;
                const uint8_t slen = data[p++];
                if (p + slen > data.size()) { err = "truncated var name"; return false; }
                p += slen;
            }
            if (p + 4u > data.size()) { err = "truncated bc hdr"; return false; }
            const uint16_t bc_len = static_cast<uint16_t>(data[p]) |
                                    (static_cast<uint16_t>(data[p + 1u]) << 8u);
            p += 4u;
            if (p + bc_len > data.size()) { err = "truncated bc payload"; return false; }
            if (bc_len >= 8u && (bc_len % 4u) == 0u) {
                RgxaShaderEntry e;
                e.file_name = fname;
                e.stage = stage;
                e.ord_in_stg = k;
                e.dwords.resize(bc_len / 4u);
                std::memcpy(e.dwords.data(), data.data() + p, bc_len);
                e.sha1 = compute_sha1(data.data() + p, bc_len);
                out.push_back(std::move(e));
            }
            p += bc_len;
        }
    }
    return true;
}

static std::vector<std::string> list_fxc_files(const std::string &dir) {
    std::vector<std::string> out;
    DIR *d = ::opendir(dir.c_str());
    if (!d) return out;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        std::string n = ent->d_name;
        if (n.size() > 4u && n.compare(n.size() - 4u, 4u, ".fxc") == 0) {
            out.push_back(std::move(n));
        }
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

static std::string json_escape(const std::string &s) {
    std::string o;
    o.reserve(s.size() + 8u);
    for (char c : s) {
        if (c == '\\') o += "\\\\";
        else if (c == '"') o += "\\\"";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else o += c;
    }
    return o;
}

} /* namespace */

int main(int argc, char **argv) {
    std::string game_dir;
    std::string json_out;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--game-dir") == 0 && i + 1 < argc) {
            game_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_out = argv[++i];
        } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            std::printf("Usage: %s [--game-dir <dir>] [--json <out.json>]\n", argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "[ERROR] Unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (game_dir.empty()) {
        const char *env_gd = std::getenv("GTA4_GAME_DIR");
        game_dir = (env_gd && env_gd[0]) ? env_gd : "../Grand Theft Auto IV-TCE";
    }

    std::vector<std::string> failures;
    auto record_fail = [&](const std::string &msg) {
        std::fprintf(stderr, "[FAIL] %s\n", msg.c_str());
        failures.push_back(msg);
    };

    /* ----------------------------------------------------------------------
     * 1. Shadow Quality 5-Site Unification & Monotonicity Verification
     * ---------------------------------------------------------------------- */
    bool shadow_quality_monotonic = true;
    {
        static const uint32_t kExpUnset[3] = {1u, 2u, 3u};
        static const uint32_t kExpZero[3]  = {1u, 1u, 1u};
        static const uint32_t kExpOne[3]   = {2u, 3u, 3u};

        for (int p = 0; p < 3; ++p) {
            if (gta4_resolve_shadow_quality(p, nullptr) != kExpUnset[p] ||
                gta4_resolve_shadow_quality(p, "")      != kExpUnset[p] ||
                gta4_resolve_shadow_quality(p, "0")     != kExpZero[p]  ||
                gta4_resolve_shadow_quality(p, "1")     != kExpOne[p]) {
                shadow_quality_monotonic = false;
            }
        }
        /* Clamping out-of-range presets */
        if (gta4_resolve_shadow_quality(-5, nullptr) != 1u ||
            gta4_resolve_shadow_quality(99, nullptr) != 3u ||
            gta4_resolve_shadow_quality(99, "0")     != 1u ||
            gta4_resolve_shadow_quality(-2, "1")     != 2u) {
            shadow_quality_monotonic = false;
        }
        /* Monotonicity across all 5 site projections (direct {1,2,3}, bool >=3, RT {512,1024,2048}) */
        const char *kHrsModes[4] = {nullptr, "", "0", "1"};
        for (const char *hrs : kHrsModes) {
            uint32_t prev_sq = 0u;
            int      prev_b  = 0;
            uint32_t prev_rt = 0u;
            for (int p = 0; p < 3; ++p) {
                uint32_t sq = gta4_resolve_shadow_quality(p, hrs);
                int      b  = (sq >= 3u) ? 1 : 0;
                uint32_t rt = (sq >= 3u) ? 2048u : ((sq == 2u) ? 1024u : 512u);
                if (p > 0 && (sq < prev_sq || b < prev_b || rt < prev_rt)) {
                    shadow_quality_monotonic = false;
                }
                prev_sq = sq;
                prev_b  = b;
                prev_rt = rt;
            }
        }
        if (!shadow_quality_monotonic) {
            record_fail("gta4_resolve_shadow_quality 5-site table failed monotonicity or expected contract");
        }
    }

    /* ----------------------------------------------------------------------
     * 2. Intentional OOB UBO / Struct / FP16 Negative Control Tests
     * ---------------------------------------------------------------------- */
    bool oob_ubo_negative_caught = false;
    {
        uint32_t *up_words = nullptr;
        uint32_t  up_count = 0u;
        if (gta4_vk_build_builtin_spv(GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE, &up_words, &up_count) == 0 &&
            up_words && up_count > 16u) {
            std::string clean_err;
            const bool clean_ok = verify_spv_module(up_words, up_count, clean_err);

            /* Negative A: Shrink UBO float4 OpTypeArray length constant from 4 -> 3
             * (reproduces exact pre-MC.3.1 add_ubo(0,1,3) + load_ubo_c(ubo,3) bug!). */
            std::vector<uint32_t> mut_a(up_words, up_words + up_count);
            uint32_t arr4_len_const_id = 0u;
            for (uint32_t pos = 5u; pos < up_count;) {
                uint32_t op = mut_a[pos] & 0xFFFFu;
                uint32_t wc = mut_a[pos] >> 16u;
                if (op == OpTypeArray && wc == 4u) {
                    arr4_len_const_id = mut_a[pos + 3u];
                    break;
                }
                pos += wc;
            }
            bool caught_a = false;
            if (arr4_len_const_id != 0u) {
                for (uint32_t pos = 5u; pos < up_count;) {
                    uint32_t op = mut_a[pos] & 0xFFFFu;
                    uint32_t wc = mut_a[pos] >> 16u;
                    if (op == OpConstant && wc == 4u && mut_a[pos + 2u] == arr4_len_const_id && mut_a[pos + 3u] == 4u) {
                        mut_a[pos + 3u] = 3u;
                        break;
                    }
                    pos += wc;
                }
                std::string err_a;
                caught_a = (!verify_spv_module(mut_a.data(), static_cast<uint32_t>(mut_a.size()), err_a) &&
                            err_a.find("OOB_ARRAY_ACCESS") != std::string::npos);
            }

            /* Negative B: Mutate OpAccessChain member index 0 -> 99 (OOB struct member) */
            std::vector<uint32_t> mut_b(up_words, up_words + up_count);
            uint32_t zero_i32_const_id = 0u;
            for (uint32_t pos = 5u; pos < up_count;) {
                uint32_t op = mut_b[pos] & 0xFFFFu;
                uint32_t wc = mut_b[pos] >> 16u;
                if (op == OpAccessChain && wc == 6u) {
                    zero_i32_const_id = mut_b[pos + 4u];
                    break;
                }
                pos += wc;
            }
            bool caught_b = false;
            if (zero_i32_const_id != 0u) {
                for (uint32_t pos = 5u; pos < up_count;) {
                    uint32_t op = mut_b[pos] & 0xFFFFu;
                    uint32_t wc = mut_b[pos] >> 16u;
                    if (op == OpConstant && wc == 4u && mut_b[pos + 2u] == zero_i32_const_id) {
                        mut_b[pos + 3u] = 99u;
                        break;
                    }
                    pos += wc;
                }
                std::string err_b;
                caught_b = (!verify_spv_module(mut_b.data(), static_cast<uint32_t>(mut_b.size()), err_b) &&
                            err_b.find("OOB_STRUCT_MEMBER") != std::string::npos);
            }

            /* Negative C: Mutate OpTypeFloat 32 -> OpTypeFloat 16 (forbidden Adreno storage width) */
            std::vector<uint32_t> mut_c(up_words, up_words + up_count);
            for (uint32_t pos = 5u; pos < up_count;) {
                uint32_t op = mut_c[pos] & 0xFFFFu;
                uint32_t wc = mut_c[pos] >> 16u;
                if (op == OpTypeFloat && wc == 3u && mut_c[pos + 2u] == 32u) {
                    mut_c[pos + 2u] = 16u;
                    break;
                }
                pos += wc;
            }
            std::string err_c;
            const bool caught_c = (!verify_spv_module(mut_c.data(), static_cast<uint32_t>(mut_c.size()), err_c) &&
                                   err_c.find("FORBIDDEN_FP16_STORAGE_TYPE") != std::string::npos);

            oob_ubo_negative_caught = (clean_ok && caught_a && caught_b && caught_c);
        }
        gta4_vk_free_spv_words(up_words);
        if (!oob_ubo_negative_caught) {
            record_fail("oob_ubo_negative_caught failed (verifier did not catch synthetic OOB/FP16 faults)");
        }
    }

    /* ----------------------------------------------------------------------
     * 3. Built-in 13 Helper Shaders Structural Audit + SGSRv2 mv_uv_max Proof
     * ---------------------------------------------------------------------- */
    uint32_t builtin_compiled      = 0u;
    uint32_t spv_structural_errors = 0u;
    bool     mv_uv_max_unclipped   = false;
    float    sgsr2_col_uv_x        = 0.0f;
    float    sgsr2_mv_uv_x         = 0.0f;
    float    sgsr2_mv_uv_sub_x     = 0.0f;
    {
        for (int k = 0; k <= static_cast<int>(GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE); ++k) {
            uint32_t *w = nullptr;
            uint32_t  wc = 0u;
            int rc = gta4_vk_build_builtin_spv(static_cast<gta4_vk_builtin_spv_kind_t>(k), &w, &wc);
            if (rc != 0 || !w || wc == 0u) {
                ++spv_structural_errors;
                record_fail("gta4_vk_build_builtin_spv failed for kind=" + std::to_string(k));
                continue;
            }
            ++builtin_compiled;
            std::string verr;
            if (!verify_spv_module(w, wc, verr)) {
                ++spv_structural_errors;
                record_fail("built-in shader kind=" + std::to_string(k) + " failed SPIR-V verify: " + verr);
            }
            if (k == static_cast<int>(GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE)) {
                /* Execute actual SPIR-V for Tier 0 DRS:
                 * b3_src = 2128x1332 inside 3040x1904 (drs_sx = 0.70, drs_sy = 0.70),
                 * while g_sgsr2_mv_img is shrunk to 2128x1332 (mv_sx = 1.0, mv_sy = 1.0).
                 * At screen UV (0.90, 0.90), s_col UV must scale to 0.63 (<= 0.70),
                 * while s_mvd UV must stay unclipped at 0.90 (> 0.70)! */
                SpvSimEnv sim{};
                sim.inputs_by_loc[2u] = {0.90f, 0.90f, 0.0f, 0.0f};
                sim.ubo_f = {
                    {1.0f / 2128.0f, 1.0f / 1332.0f, 2128.0f, 1332.0f},
                    {0.0f, 0.0f, 0.0f, 0.35f},
                    {1.0f / 3040.0f, 1.0f / 1904.0f, 0.85f, 1.25f},
                    {0.70f, 0.70f, 1.0f, 1.0f}
                };
                sim.sampler_texel_by_binding[0u] = {0.5f, 0.5f, 0.5f, 1.0f};
                sim.sampler_texel_by_binding[1u] = {0.0f, 0.0f, 0.5f, 1.0f};
                sim.sampler_texel_by_binding[2u] = {0.5f, 0.5f, 0.5f, 1.0f};
                const bool ok1 = eval_spv_straight_line(w, wc, sim);
                bool got_col = false, got_mv = false;
                for (const auto &se : sim.samples) {
                    if (se.binding == 0u && !got_col) {
                        sgsr2_col_uv_x = se.uv[0];
                        got_col = true;
                    } else if (se.binding == 1u) {
                        sgsr2_mv_uv_x = se.uv[0];
                        got_mv = true;
                    }
                }

                /* Case 2: b3_src = 1520x952 inside 2128x1332 Tier 0 MV cap (mv_sx = 1520/2128 = 0.714286)
                 * while drs_sx = 1520/3040 = 0.50. At screen UV = 0.9999, mv_uv must clamp to
                 * mv_uv_max = 0.714286 - 0.5/2128 (~0.714051), NOT uv_max (~0.499836)! */
                SpvSimEnv sim2{};
                sim2.inputs_by_loc[2u] = {0.9999f, 0.9999f, 0.0f, 0.0f};
                const float mv_sx = 1520.0f / 2128.0f;
                const float mv_sy = 952.0f / 1332.0f;
                sim2.ubo_f = {
                    {1.0f / 1520.0f, 1.0f / 952.0f, 1520.0f, 952.0f},
                    {0.0f, 0.0f, 0.0f, 0.35f},
                    {1.0f / 3040.0f, 1.0f / 1904.0f, 0.85f, 1.25f},
                    {0.50f, 0.50f, mv_sx, mv_sy}
                };
                const bool ok2 = eval_spv_straight_line(w, wc, sim2);
                for (const auto &se : sim2.samples) {
                    if (se.binding == 1u) sgsr2_mv_uv_sub_x = se.uv[0];
                }
                const float expected_mv_max = mv_sx - 0.5f / 2128.0f;
                mv_uv_max_unclipped = (ok1 && ok2 && got_col && got_mv &&
                                       std::fabs(sgsr2_col_uv_x - 0.63f) < 1e-4f &&
                                       std::fabs(sgsr2_mv_uv_x - 0.90f) < 1e-4f &&
                                       sgsr2_mv_uv_x > 0.70f + 0.15f &&
                                       std::fabs(sgsr2_mv_uv_sub_x - expected_mv_max) < 1e-4f);
            }
            gta4_vk_free_spv_words(w);
        }
        if (!mv_uv_max_unclipped) {
            record_fail("SGSRv2 mv_uv_max_unclipped numerical SPIR-V check failed");
        }
    }

    /* ----------------------------------------------------------------------
     * 4. Full 2,354 Unique BYOG rgxa Shaders (atidx10 | update) Compilation
     * ---------------------------------------------------------------------- */
    uint32_t rgxa_unique_compiled = 0u;
    uint32_t rgxa_unique_vs       = 0u;
    uint32_t rgxa_unique_ps       = 0u;
    uint32_t fxc_files_scanned    = 0u;
    uint32_t r32f_variants_tested = 0u;
    {
        const std::string d_atidx = game_dir + "/common/shaders/win32_30_atidx10";
        const std::string d_upd   = game_dir + "/update/common/shaders/win32_30";
        const std::string dirs[2] = {d_atidx, d_upd};

        std::set<std::pair<int, Sha1Digest>> seen;
        std::vector<RgxaShaderEntry>         unique_entries;

        for (const std::string &dir : dirs) {
            auto files = list_fxc_files(dir);
            if (files.empty()) {
                record_fail("no .fxc files found in " + dir);
                continue;
            }
            for (const std::string &fn : files) {
                ++fxc_files_scanned;
                std::vector<RgxaShaderEntry> entries;
                std::string perr;
                if (!parse_rgxa_file(dir + "/" + fn, fn, entries, perr)) {
                    ++spv_structural_errors;
                    record_fail(perr);
                    continue;
                }
                for (auto &e : entries) {
                    if (seen.insert({e.stage, e.sha1}).second) {
                        unique_entries.push_back(std::move(e));
                    }
                }
            }
        }

        gta4_vk_spv_options_t default_opts{};
        default_opts.ps_allowed_loc_mask = 0xFFFFFFFFu;
        default_opts.disable_depth_out   = 1;
        default_opts.disable_fp16        = 0;
        default_opts.strict_fp16_taint   = 0;

        for (const auto &e : unique_entries) {
            gta4_vk_shader_info_t info{};
            char err_buf[256]{};
            int rc = gta4_vk_translate_sm3_to_spv(
                e.dwords.data(), static_cast<uint32_t>(e.dwords.size()),
                e.stage, &default_opts, &info, err_buf, sizeof(err_buf));
            if (rc != 0 || !info.spv_words || info.spv_word_count == 0u) {
                ++spv_structural_errors;
                record_fail("translate failed for " + e.file_name + " stage=" +
                            std::to_string(e.stage) + ": " + err_buf);
                continue;
            }
            std::string verr;
            if (!verify_spv_module(info.spv_words, info.spv_word_count, verr)) {
                ++spv_structural_errors;
                record_fail("SPIR-V verify failed for " + e.file_name + " #" +
                            std::to_string(e.ord_in_stg) + ": " + verr);
                gta4_vk_free_shader_info(&info);
                continue;
            }
            const uint32_t smask = info.sampler_mask;
            gta4_vk_free_shader_info(&info);

            ++rgxa_unique_compiled;
            if (e.stage == 0) ++rgxa_unique_vs;
            else ++rgxa_unique_ps;

            /* Also compile & verify R32F Vogel disk variants for PS using sampler s15 */
            if (e.stage == 1 && ((smask >> 15u) & 1u) != 0u) {
                gta4_vk_spv_options_t r_opts = default_opts;
                r_opts.depth_sampler_mask   = (1u << 15u);
                r_opts.r32f_shadow_samp_mask = (1u << 15u);
                r_opts.r32f_vogel_taps      = 4u;
                r_opts.r32f_vogel_radius    = 1.5f;
                r_opts.r32f_shadow_bias     = gta4_vk_resolve_r32f_shadow_bias(5.0f, nullptr);
                gta4_vk_shader_info_t r_info{};
                if (gta4_vk_translate_sm3_to_spv(
                        e.dwords.data(), static_cast<uint32_t>(e.dwords.size()),
                        1, &r_opts, &r_info, err_buf, sizeof(err_buf)) != 0 ||
                    !verify_spv_module(r_info.spv_words, r_info.spv_word_count, verr)) {
                    ++spv_structural_errors;
                    record_fail("R32F Vogel variant failed for " + e.file_name + ": " + verr);
                } else {
                    ++r32f_variants_tested;
                }
                gta4_vk_free_shader_info(&r_info);
            }
        }

        if (rgxa_unique_compiled != 2354u) {
            record_fail("expected 2354 unique rgxa shaders, compiled " + std::to_string(rgxa_unique_compiled));
        }
    }

    /* ----------------------------------------------------------------------
     * 5. Empirical R32F Daytime Cascade Polarity + Non-Cancelling Vogel Bias
     * ---------------------------------------------------------------------- */
    bool  r32f_bias_polarity_verified = false;
    bool  r32f_bias_non_cancelling    = false;
    float cov_acne_unbiased           = -1.0f;
    float cov_acne_neg_bias           = -1.0f;
    float cov_acne_pos_bias           = -1.0f;
    float cov_occluded_neg_bias       = -1.0f;
    {
        using namespace gta4::sm3;
        const std::string c_dir = game_dir + "/common/shaders/win32_30";
        std::vector<RgxaShaderEntry> gen_e, conv_e, def_e;
        std::string perr;
        const bool loaded = parse_rgxa_file(c_dir + "/cascadeGen.fxc", "cascadeGen.fxc", gen_e, perr) &&
                            parse_rgxa_file(c_dir + "/cascadeConvert.fxc", "cascadeConvert.fxc", conv_e, perr) &&
                            parse_rgxa_file(c_dir + "/deferred_lighting.fxc", "deferred_lighting.fxc", def_e, perr);

        bool gen_inverted_z   = false;
        bool conv_clear_m100  = false;
        bool def_sub_map_cmp1 = false;
        const RgxaShaderEntry *ps36_entry = nullptr;

        if (loaded) {
            /* 5a. cascadeGen.fxc VS#0: verify ADD o0.z, -r0.z, 1.0 (inverted hardware Z) */
            for (const auto &e : gen_e) {
                if (e.stage == 0 && e.ord_in_stg == 0u) {
                    ParsedShader ps{};
                    std::string serr;
                    if (parse_bytecode(e.dwords.data(), static_cast<uint32_t>(e.dwords.size()), 0, ps, serr)) {
                        for (const auto &in : ps.insns) {
                            if (in.op == OP_ADD && in.ops.size() >= 3u &&
                                in.ops[0].rtype == REG_OUTPUT && in.ops[0].rnum == 0u &&
                                decode_wmask(in.ops[0].token) == 0x4u /* .z */ &&
                                decode_src_mod(in.ops[1].token) == SMOD_NEG) {
                                gen_inverted_z = true;
                            }
                        }
                    }
                }
            }

            /* 5b. cascadeConvert.fxc PS#1: verify DEF c0.x = -100.0f (0xC2C80000) sky clear */
            for (const auto &e : conv_e) {
                if (e.stage == 1 && e.ord_in_stg == 1u) {
                    ParsedShader ps{};
                    std::string serr;
                    if (parse_bytecode(e.dwords.data(), static_cast<uint32_t>(e.dwords.size()), 1, ps, serr)) {
                        auto it = ps.def_floats.find(0u);
                        if (it != ps.def_floats.end() && it->second.bits[0] == 0xC2C80000u) {
                            conv_clear_m100 = true;
                        }
                    }
                }
            }

            /* 5c. deferred_lighting.fxc PS#1 & PS#36: verify TEXLD s15 -> ADD (z_frag, -z_map) -> CMP (..., 1.0, 0.0) */
            for (const auto &e : def_e) {
                if (e.stage == 1 && e.ord_in_stg == 36u) ps36_entry = &e;
                if (e.stage == 1 && e.ord_in_stg == 1u) {
                    ParsedShader ps{};
                    std::string serr;
                    if (parse_bytecode(e.dwords.data(), static_cast<uint32_t>(e.dwords.size()), 1, ps, serr)) {
                        auto c3 = ps.def_floats.find(3u); /* c3 = [1.0, 0.0, 1.5, 1/12] */
                        const bool c3_1_0 = (c3 != ps.def_floats.end() &&
                                             c3->second.bits[0] == 0x3F800000u &&
                                             c3->second.bits[1] == 0x00000000u);
                        bool saw_s15_neg_cmp = false;
                        for (size_t idx = 0; idx + 2u < ps.insns.size(); ++idx) {
                            const auto &i0 = ps.insns[idx];
                            const auto &i1 = ps.insns[idx + 1u];
                            const auto &i2 = ps.insns[idx + 2u];
                            if (i0.op == OP_TEXLD && i0.ops.size() >= 3u && (i0.ops[2].rnum & 0xFu) == 15u &&
                                i1.op == OP_ADD && i1.ops.size() >= 3u &&
                                i1.ops[2].rtype == REG_TEMP && i1.ops[2].rnum == i0.ops[0].rnum &&
                                decode_src_mod(i1.ops[2].token) == SMOD_NEG &&
                                i2.op == OP_CMP && i2.ops.size() >= 4u &&
                                i2.ops[2].rtype == REG_CONST && i2.ops[2].rnum == 3u) {
                                saw_s15_neg_cmp = true;
                                break;
                            }
                        }
                        def_sub_map_cmp1 = (c3_1_0 && saw_s15_neg_cmp);
                    }
                }
            }
        }

        /* 5d. Verify helper contract: ABI=8, signed negative unit (-8e-5), clamp ±0.0025, 1e6 quantization */
        const float def_b5   = gta4_vk_resolve_r32f_shadow_bias(5.0f, nullptr);
        const float zero_b5  = gta4_vk_resolve_r32f_shadow_bias(5.0f, "0");
        const float clamp_lo = gta4_vk_resolve_r32f_shadow_bias(500.0f, "-1e-3");
        const float clamp_hi = gta4_vk_resolve_r32f_shadow_bias(500.0f, "1e-3");
        const uint32_t q1    = gta4_vk_quantize_r32f_shadow_bias(-0.000080f);
        const uint32_t q2    = gta4_vk_quantize_r32f_shadow_bias(-0.000081f);
        const bool helper_ok = (gta4_vk_get_translator_abi() == 8u &&
                                GTA4_VK_TRANSLATOR_ABI == 8u &&
                                std::fabs(def_b5 - (-0.0004f)) < 1e-7f &&
                                zero_b5 == 0.0f &&
                                std::fabs(clamp_lo - (-0.0025f)) < 1e-7f &&
                                std::fabs(clamp_hi - 0.0025f) < 1e-7f &&
                                q1 != q2);

        r32f_bias_polarity_verified = (gen_inverted_z && conv_clear_m100 && def_sub_map_cmp1 && helper_ok);
        if (!r32f_bias_polarity_verified) {
            record_fail("r32f_bias_polarity_verified failed empirical FXC or helper check");
        }

        /* 5e. Numerical execution of real deferred_lighting.fxc PS#36 (1-tap s15 shadow collector):
         * Set UBO matrices so world pos -> z_frag = 0.5000f:
         *   gDeferredProjParams (c66) = {0, 0, 0, -1} => depth -> r0.x = 1.0
         *   gViewInverse[3]     (c15) = {0, 0, 0, 1}, v1 = {0, 0, 0, 1} => worldPos = (0,0,0)
         *   gShadowMatrix[3]    (c63) = {0.5, 0.5, 0, 0.5000f} => r1.xyz = c63.xyw = {0.5, 0.5, 0.5000f} => z_frag = 0.5000f!
         *   s15 texel z_map = 0.50025f (sloped same-surface self-shadow acne: z_map = z_frag + 2.5e-4 > z_frag!). */
        if (ps36_entry != nullptr) {
            auto run_ps36 = [&](float bias_val, float z_map_val, uint32_t *out_bias_fadds) -> float {
                gta4_vk_spv_options_t opts{};
                opts.ps_allowed_loc_mask   = 0xFFFFFFFFu;
                opts.disable_depth_out     = 1;
                opts.depth_sampler_mask    = (1u << 15u);
                opts.r32f_shadow_samp_mask = (1u << 15u);
                opts.r32f_vogel_taps       = 4u;
                opts.r32f_vogel_radius     = 1.5f;
                opts.r32f_shadow_bias      = bias_val;

                gta4_vk_shader_info_t info{};
                if (gta4_vk_translate_sm3_to_spv(
                        ps36_entry->dwords.data(),
                        static_cast<uint32_t>(ps36_entry->dwords.size()),
                        1, &opts, &info, nullptr, 0u) != 0) {
                    return -1.0f;
                }

                /* Count distinct negative tap_bias constants in SPIR-V to prove radial scaling
                 * and confirm bias_val itself is NOT added to z0_var (only scaled 0.5 + 0.5*rk/rad taps exist!). */
                if (out_bias_fadds) {
                    std::unordered_set<uint32_t> tap_consts;
                    const float rad = 1.5f;
                    bool exact_raw_bias_const_found = false;
                    uint32_t raw_bits = 0u;
                    std::memcpy(&raw_bits, &bias_val, 4u);
                    for (uint32_t pos = 5u; pos < info.spv_word_count;) {
                        uint32_t op = info.spv_words[pos] & 0xFFFFu;
                        uint32_t wc = info.spv_words[pos] >> 16u;
                        if (op == OpConstant && wc == 4u) {
                            uint32_t cb = info.spv_words[pos + 3u];
                            if (cb == raw_bits && bias_val != 0.0f) {
                                exact_raw_bias_const_found = true;
                            }
                            for (uint32_t gi = 0u; gi < 4u; ++gi) {
                                float rk = std::sqrt((static_cast<float>(gi) + 0.5f) / 4.0f) * rad;
                                float tb = bias_val * (0.5f + 0.5f * (rk / rad));
                                uint32_t tbits = 0u;
                                std::memcpy(&tbits, &tb, 4u);
                                if (cb == tbits) tap_consts.insert(gi);
                            }
                        }
                        pos += wc;
                    }
                    *out_bias_fadds = (!exact_raw_bias_const_found)
                        ? static_cast<uint32_t>(tap_consts.size())
                        : 0u;
                }

                SpvSimEnv sim{};
                sim.inputs_by_loc[2u] = {0.5f, 0.5f, 0.0f, 0.0f}; /* v0 = TEXCOORD0 */
                sim.inputs_by_loc[3u] = {0.0f, 0.0f, 0.0f, 1.0f}; /* v1 = TEXCOORD1 */
                sim.ubo_f.assign(256u, {0.0f, 0.0f, 0.0f, 0.0f});
                sim.ubo_f[14u] = {0.0f, 0.0f, 1.0f, 0.0f};
                sim.ubo_f[15u] = {0.0f, 0.0f, 0.0f, 1.0f};
                sim.ubo_f[57u] = {1.0f, 0.0f, 0.0f, 0.0f};
                sim.ubo_f[58u] = {1.0f, 0.0f, 0.0f, 0.0f};
                sim.ubo_f[63u] = {0.5f, 0.5f, 0.0f, 0.5000f};
                sim.ubo_f[66u] = {0.0f, 0.0f, 0.0f, -1.0f};
                sim.sampler_texel_by_binding[4u]  = {1.0f, 0.0f, 0.0f, 1.0f};
                sim.sampler_texel_by_binding[15u] = {z_map_val, 0.0f, 0.0f, 1.0f};
                sim.sampler_size_by_binding[15u]  = {1024, 1024};

                bool ok = eval_spv_straight_line(info.spv_words, info.spv_word_count, sim);
                gta4_vk_free_shader_info(&info);
                if (!ok || sim.outputs_by_loc.find(0u) == sim.outputs_by_loc.end()) return -1.0f;
                return sim.outputs_by_loc[0u][3]; /* PS#36 writes shadow factor to oC0.w */
            };

            uint32_t distinct_radial_taps = 0u;
            cov_acne_unbiased     = run_ps36(0.0f,     0.50025f, nullptr);
            cov_acne_neg_bias     = run_ps36(-0.0004f, 0.50025f, &distinct_radial_taps);
            cov_acne_pos_bias     = run_ps36(+0.0004f, 0.50025f, nullptr);
            cov_occluded_neg_bias = run_ps36(-0.0004f, 0.51000f, nullptr);

            /* At z_frag=0.5000, z_map=0.50025 (delta = +0.00025 acne):
             *   - Unbiased (0.0f): all 4 taps fail (z_frag - z_map = -0.00025 < 0) => cov == 0.0f
             *   - Wrong positive bias (+0.0004f): all 4 taps fail even harder => cov == 0.0f
             *   - Correct negative radial bias (-0.0004f): tap_bias for gi=0..3 is
             *     {-0.0002707, -0.0003225, -0.0003581, -0.0003873} (all 4 < -0.00025!) => cov == 1.0f!
             *   - True occluder (z_map=0.51000f) with -0.0004f bias: cov == 0.0f (real shadow intact!). */
            r32f_bias_non_cancelling = (distinct_radial_taps == 4u &&
                                        std::fabs(cov_acne_unbiased - 0.0f) < 1e-5f &&
                                        std::fabs(cov_acne_pos_bias - 0.0f) < 1e-5f &&
                                        cov_acne_neg_bias > 0.99f &&
                                        std::fabs(cov_occluded_neg_bias - 0.0f) < 1e-5f);
        }
        if (!r32f_bias_non_cancelling) {
            record_fail("r32f_bias_non_cancelling failed numerical SPIR-V Vogel evaluation");
        }
    }

    const bool all_ok = (failures.empty() &&
                         rgxa_unique_compiled == 2354u &&
                         builtin_compiled == 13u &&
                         spv_structural_errors == 0u &&
                         oob_ubo_negative_caught &&
                         shadow_quality_monotonic &&
                         r32f_bias_non_cancelling &&
                         r32f_bias_polarity_verified &&
                         mv_uv_max_unclipped);

    char json_buf[4096];
    std::snprintf(
        json_buf, sizeof(json_buf),
        "{\n"
        "  \"schema_version\": \"2.1.0\",\n"
        "  \"milestone\": \"MC.3.1\",\n"
        "  \"translator_abi\": %u,\n"
        "  \"fxc_files_scanned\": %u,\n"
        "  \"rgxa_unique_vs\": %u,\n"
        "  \"rgxa_unique_ps\": %u,\n"
        "  \"rgxa_unique_compiled\": %u,\n"
        "  \"builtin_helpers_compiled\": %u,\n"
        "  \"r32f_variants_compiled\": %u,\n"
        "  \"spv_structural_errors\": %u,\n"
        "  \"oob_ubo_negative_caught\": %s,\n"
        "  \"shadow_quality_5sites_monotonic\": %s,\n"
        "  \"r32f_bias_non_cancelling\": %s,\n"
        "  \"r32f_bias_polarity_verified\": %s,\n"
        "  \"mv_uv_max_unclipped\": %s,\n"
        "  \"empirical_polarity_proof\": {\n"
        "    \"cascade_gen_vs0_hw_z\": \"oPos.z = 1.0 - min(r0.z, 1.0) (inverted Z; larger R32F r0.w is closer to sun)\",\n"
        "    \"cascade_convert_ps1_clear\": -100.0,\n"
        "    \"deferred_lighting_ps1_cmp\": \"CMP(z_frag - z_map, 1.0_lit, 0.0_shadow) on s15 (gShadowZSamplerDir)\",\n"
        "    \"verified_default_bias_unit\": -0.00008,\n"
        "    \"cov_acne_unbiased\": %.6f,\n"
        "    \"cov_acne_neg_bias\": %.6f,\n"
        "    \"cov_acne_pos_bias\": %.6f,\n"
        "    \"cov_true_occluder_neg_bias\": %.6f\n"
        "  },\n"
        "  \"sgsr2_mv_eval_proof\": {\n"
        "    \"col_uv_at_0p90_drs0p70\": %.6f,\n"
        "    \"mv_uv_at_0p90_mv1p00\": %.6f,\n"
        "    \"mv_uv_clamped_subrect\": %.6f\n"
        "  },\n"
        "  \"failure_count\": %zu,\n"
        "  \"first_failure\": \"%s\",\n"
        "  \"pass\": %s\n"
        "}\n",
        gta4_vk_get_translator_abi(),
        fxc_files_scanned,
        rgxa_unique_vs,
        rgxa_unique_ps,
        rgxa_unique_compiled,
        builtin_compiled,
        r32f_variants_tested,
        spv_structural_errors,
        oob_ubo_negative_caught ? "true" : "false",
        shadow_quality_monotonic ? "true" : "false",
        r32f_bias_non_cancelling ? "true" : "false",
        r32f_bias_polarity_verified ? "true" : "false",
        mv_uv_max_unclipped ? "true" : "false",
        cov_acne_unbiased,
        cov_acne_neg_bias,
        cov_acne_pos_bias,
        cov_occluded_neg_bias,
        sgsr2_col_uv_x,
        sgsr2_mv_uv_x,
        sgsr2_mv_uv_sub_x,
        failures.size(),
        failures.empty() ? "" : json_escape(failures.front()).c_str(),
        all_ok ? "true" : "false");

    if (!json_out.empty()) {
        std::string tmp_path = json_out + ".tmp";
        FILE *fp = std::fopen(tmp_path.c_str(), "wb");
        if (!fp) {
            std::fprintf(stderr, "[ERROR] Cannot open %s for writing\n", tmp_path.c_str());
            return 1;
        }
        std::fwrite(json_buf, 1u, std::strlen(json_buf), fp);
        std::fclose(fp);
        if (std::rename(tmp_path.c_str(), json_out.c_str()) != 0) {
            std::fprintf(stderr, "[ERROR] Atomic rename to %s failed\n", json_out.c_str());
            return 1;
        }
    }

    std::printf("[MC.3.1] rgxa=%u (VS=%u PS=%u) builtins=%u r32f_vars=%u spv_err=%u "
                "oob_caught=%d sq_mono=%d bias_ok=%d pol_ok=%d mv_unclipped=%d -> %s\n",
                rgxa_unique_compiled, rgxa_unique_vs, rgxa_unique_ps,
                builtin_compiled, r32f_variants_tested, spv_structural_errors,
                oob_ubo_negative_caught ? 1 : 0,
                shadow_quality_monotonic ? 1 : 0,
                r32f_bias_non_cancelling ? 1 : 0,
                r32f_bias_polarity_verified ? 1 : 0,
                mv_uv_max_unclipped ? 1 : 0,
                all_ok ? "PASS" : "FAIL");
    return all_ok ? 0 : 1;
}
