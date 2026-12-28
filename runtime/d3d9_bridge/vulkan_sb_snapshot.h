/*
 * runtime/d3d9_bridge/vulkan_sb_snapshot.h
 *
 * Pure C11 / C++20 D3D9 StateBlock snapshot, mask initialization, COM reference
 * lifetime management, and immutable SPSC clone contract (D-C5).
 *
 * Invariants:
 *   - ZERO Vulkan header dependencies (compiles standalone on macOS & Android).
 *   - Supports D3DSBT_ALL (1), D3DSBT_PIXELSTATE (2), D3DSBT_VERTEXSTATE (3),
 *     and custom BeginStateBlock..EndStateBlock recordings (0).
 *   - Strictly AddRefs new COM object handles BEFORE Releasing old handles.
 *   - Stream capture ALWAYS updates offset & stride even when VB handle is unchanged.
 *   - SPSC VKS_APPLY_SB transfers an immutable heap clone owning its own COM refs
 *     (never a raw VkStateBlockObj pointer), preventing race/UAF across threads.
 */
#ifndef GTA4_VULKAN_SB_SNAPSHOT_H
#define GTA4_VULKAN_SB_SNAPSHOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define GTA4_VK_SB_INLINE static inline __attribute__((unused))
#else
#define GTA4_VK_SB_INLINE static inline
#endif

#define GTA4_VK_SB_TYPE_RECORDED    0u
#define GTA4_VK_SB_TYPE_ALL         1u
#define GTA4_VK_SB_TYPE_PIXELSTATE  2u
#define GTA4_VK_SB_TYPE_VERTEXSTATE 3u

#define GTA4_VK_SB_RS_COUNT         256u
#define GTA4_VK_SB_SAMP_SLOTS       20u
#define GTA4_VK_SB_SAMP_TYPES       16u
#define GTA4_VK_SB_TSS_STAGES       8u
#define GTA4_VK_SB_TSS_TYPES        32u
#define GTA4_VK_SB_STREAM_COUNT     16u
#define GTA4_VK_SB_VS_CONST_F_COUNT 256u
#define GTA4_VK_SB_PS_CONST_F_COUNT 224u
#define GTA4_VK_SB_CONST_I_COUNT    16u
#define GTA4_VK_SB_CONST_B_COUNT    16u
#define GTA4_VK_SB_CLIP_COUNT       6u
#define GTA4_VK_SB_XFORM_COUNT      300u

typedef struct gta4_vk_sb_viewport {
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
    float    minz;
    float    maxz;
} gta4_vk_sb_viewport_t;

typedef struct gta4_vk_sb_rect {
    int32_t l;
    int32_t t;
    int32_t r;
    int32_t b;
} gta4_vk_sb_rect_t;

typedef struct gta4_vk_sb_ref_ops {
    void (*addref)(uint32_t guest_va, void *user);
    void (*release)(uint32_t guest_va, void *user);
    void (*bind_slot)(uint32_t *slot_va, uint32_t new_va, void *user);
    void *user;
} gta4_vk_sb_ref_ops_t;

typedef struct gta4_vk_sb_device_state {
    uint32_t              rs[GTA4_VK_SB_RS_COUNT];
    uint32_t              samp[GTA4_VK_SB_SAMP_SLOTS][GTA4_VK_SB_SAMP_TYPES];
    uint32_t              tss[GTA4_VK_SB_TSS_STAGES][GTA4_VK_SB_TSS_TYPES];
    uint32_t              tex_va[GTA4_VK_SB_SAMP_SLOTS];
    uint32_t              streams_vb[GTA4_VK_SB_STREAM_COUNT];
    uint32_t              streams_off[GTA4_VK_SB_STREAM_COUNT];
    uint32_t              streams_stride[GTA4_VK_SB_STREAM_COUNT];
    uint32_t              streams_freq[GTA4_VK_SB_STREAM_COUNT];
    uint32_t              ib_va;
    uint32_t              decl_va;
    uint32_t              fvf;
    uint32_t              vs_va;
    uint32_t              ps_va;
    float                 vs_f[GTA4_VK_SB_VS_CONST_F_COUNT][4];
    float                 ps_f[GTA4_VK_SB_PS_CONST_F_COUNT][4];
    int32_t               vs_i[GTA4_VK_SB_CONST_I_COUNT][4];
    int32_t               ps_i[GTA4_VK_SB_CONST_I_COUNT][4];
    uint32_t              vs_b[GTA4_VK_SB_CONST_B_COUNT];
    uint32_t              ps_b[GTA4_VK_SB_CONST_B_COUNT];
    gta4_vk_sb_viewport_t vp;
    gta4_vk_sb_rect_t     scissor;
    uint8_t               has_scissor;
    float                 clip_planes[GTA4_VK_SB_CLIP_COUNT][4];
    float                 transforms[GTA4_VK_SB_XFORM_COUNT][16];
} gta4_vk_sb_device_state_t;

typedef struct gta4_vk_sb_dirty_out {
    uint32_t samp_dirty_mask;
    uint32_t tex_samp_dirty_mask;
    uint32_t vs_f_hi;
    uint32_t ps_f_hi;
    uint8_t  vs_c_dirty;
    uint8_t  ps_c_dirty;
    uint8_t  vs_i_used;
    uint8_t  ps_i_used;
} gta4_vk_sb_dirty_out_t;

typedef struct gta4_vk_sb_snapshot {
    uint32_t              sb_type;
    uint32_t              rs[GTA4_VK_SB_RS_COUNT];
    uint32_t              samp[GTA4_VK_SB_SAMP_SLOTS][GTA4_VK_SB_SAMP_TYPES];
    uint32_t              tss[GTA4_VK_SB_TSS_STAGES][GTA4_VK_SB_TSS_TYPES];
    uint32_t              tex_va[GTA4_VK_SB_SAMP_SLOTS];
    uint32_t              streams_vb[GTA4_VK_SB_STREAM_COUNT];
    uint32_t              streams_off[GTA4_VK_SB_STREAM_COUNT];
    uint32_t              streams_stride[GTA4_VK_SB_STREAM_COUNT];
    uint32_t              streams_freq[GTA4_VK_SB_STREAM_COUNT];
    uint32_t              ib_va;
    uint32_t              decl_va;
    uint32_t              fvf;
    uint32_t              vs_va;
    uint32_t              ps_va;
    float                 vs_f[GTA4_VK_SB_VS_CONST_F_COUNT][4];
    float                 ps_f[GTA4_VK_SB_PS_CONST_F_COUNT][4];
    int32_t               vs_i[GTA4_VK_SB_CONST_I_COUNT][4];
    int32_t               ps_i[GTA4_VK_SB_CONST_I_COUNT][4];
    uint32_t              vs_b[GTA4_VK_SB_CONST_B_COUNT];
    uint32_t              ps_b[GTA4_VK_SB_CONST_B_COUNT];
    gta4_vk_sb_viewport_t vp;
    gta4_vk_sb_rect_t     scissor;
    uint8_t               has_scissor;
    float                 clip_planes[GTA4_VK_SB_CLIP_COUNT][4];
    float                 transforms[GTA4_VK_SB_XFORM_COUNT][16];

    /* Inclusion masks */
    uint8_t               rs_set[GTA4_VK_SB_RS_COUNT];
    uint8_t               samp_set[GTA4_VK_SB_SAMP_SLOTS][GTA4_VK_SB_SAMP_TYPES];
    uint8_t               tss_set[GTA4_VK_SB_TSS_STAGES][GTA4_VK_SB_TSS_TYPES];
    uint8_t               tex_set[GTA4_VK_SB_SAMP_SLOTS];
    uint8_t               stream_set[GTA4_VK_SB_STREAM_COUNT];
    uint8_t               stream_freq_set[GTA4_VK_SB_STREAM_COUNT];
    uint8_t               ib_set;
    uint8_t               decl_set;
    uint8_t               fvf_set;
    uint8_t               vs_set;
    uint8_t               ps_set;
    uint8_t               vp_set;
    uint8_t               scissor_set;
    uint8_t               clip_mask;
    uint16_t              vs_i_mask;
    uint16_t              ps_i_mask;
    uint16_t              vs_b_mask;
    uint16_t              ps_b_mask;
    uint64_t              vs_f_mask[4];
    uint64_t              ps_f_mask[4];
    uint64_t              xform_mask[5];
} gta4_vk_sb_snapshot_t;

GTA4_VK_SB_INLINE uint32_t gta4_vk_sb_map_sampler_stage(uint32_t stage) {
    return (stage >= 257u && stage <= 260u) ? (16u + (stage - 257u)) : stage;
}

/* Assign COM reference in snapshot: strictly AddRef(new) BEFORE Release(old). */
GTA4_VK_SB_INLINE void gta4_vk_sb_assign_com_ref(uint32_t *slot_va,
                                             uint32_t new_va,
                                             const gta4_vk_sb_ref_ops_t *ops) {
    uint32_t old_va = *slot_va;
    if (old_va == new_va) return;
    if (ops && ops->addref && new_va != 0u) {
        ops->addref(new_va, ops->user);
    }
    *slot_va = new_va;
    if (ops && ops->release && old_va != 0u) {
        ops->release(old_va, ops->user);
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_bind_device_slot(uint32_t *slot_va,
                                               uint32_t new_va,
                                               const gta4_vk_sb_ref_ops_t *bind_ops) {
    if (bind_ops && bind_ops->bind_slot) {
        bind_ops->bind_slot(slot_va, new_va, bind_ops->user);
    } else {
        gta4_vk_sb_assign_com_ref(slot_va, new_va, bind_ops);
    }
}

/* Release all public COM references owned by a snapshot (idempotent). */
GTA4_VK_SB_INLINE void gta4_vk_sb_release_refs(gta4_vk_sb_snapshot_t *snap,
                                           const gta4_vk_sb_ref_ops_t *ops) {
    uint32_t i;
    if (!snap) return;
    for (i = 0u; i < GTA4_VK_SB_SAMP_SLOTS; ++i) {
        if (snap->tex_va[i] != 0u) {
            uint32_t old_va = snap->tex_va[i];
            snap->tex_va[i] = 0u;
            if (ops && ops->release) ops->release(old_va, ops->user);
        }
    }
    for (i = 0u; i < GTA4_VK_SB_STREAM_COUNT; ++i) {
        if (snap->streams_vb[i] != 0u) {
            uint32_t old_va = snap->streams_vb[i];
            snap->streams_vb[i] = 0u;
            if (ops && ops->release) ops->release(old_va, ops->user);
        }
    }
    if (snap->ib_va != 0u) {
        uint32_t old_va = snap->ib_va;
        snap->ib_va = 0u;
        if (ops && ops->release) ops->release(old_va, ops->user);
    }
    if (snap->decl_va != 0u) {
        uint32_t old_va = snap->decl_va;
        snap->decl_va = 0u;
        if (ops && ops->release) ops->release(old_va, ops->user);
    }
    if (snap->vs_va != 0u) {
        uint32_t old_va = snap->vs_va;
        snap->vs_va = 0u;
        if (ops && ops->release) ops->release(old_va, ops->user);
    }
    if (snap->ps_va != 0u) {
        uint32_t old_va = snap->ps_va;
        snap->ps_va = 0u;
        if (ops && ops->release) ops->release(old_va, ops->user);
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_retain_refs(const gta4_vk_sb_snapshot_t *snap,
                                          const gta4_vk_sb_ref_ops_t *ops) {
    uint32_t i;
    if (!snap || !ops || !ops->addref) return;
    for (i = 0u; i < GTA4_VK_SB_SAMP_SLOTS; ++i) {
        if (snap->tex_set[i] && snap->tex_va[i] != 0u) ops->addref(snap->tex_va[i], ops->user);
    }
    for (i = 0u; i < GTA4_VK_SB_STREAM_COUNT; ++i) {
        if (snap->stream_set[i] && snap->streams_vb[i] != 0u) ops->addref(snap->streams_vb[i], ops->user);
    }
    if (snap->ib_set && snap->ib_va != 0u) ops->addref(snap->ib_va, ops->user);
    if (snap->decl_set && snap->decl_va != 0u) ops->addref(snap->decl_va, ops->user);
    if (snap->vs_set && snap->vs_va != 0u) ops->addref(snap->vs_va, ops->user);
    if (snap->ps_set && snap->ps_va != 0u) ops->addref(snap->ps_va, ops->user);
}

/* Capture current device state for all states already marked in snap's mask. */
GTA4_VK_SB_INLINE void gta4_vk_sb_capture(gta4_vk_sb_snapshot_t *snap,
                                      const gta4_vk_sb_device_state_t *dev,
                                      const gta4_vk_sb_ref_ops_t *ops) {
    uint32_t i, s, t, w;
    if (!snap || !dev) return;

    for (i = 0u; i < GTA4_VK_SB_RS_COUNT; ++i) {
        if (snap->rs_set[i]) snap->rs[i] = dev->rs[i];
    }
    for (s = 0u; s < GTA4_VK_SB_SAMP_SLOTS; ++s) {
        for (t = 0u; t < GTA4_VK_SB_SAMP_TYPES; ++t) {
            if (snap->samp_set[s][t]) snap->samp[s][t] = dev->samp[s][t];
        }
        if (snap->tex_set[s]) {
            gta4_vk_sb_assign_com_ref(&snap->tex_va[s], dev->tex_va[s], ops);
        }
    }
    for (s = 0u; s < GTA4_VK_SB_TSS_STAGES; ++s) {
        for (t = 0u; t < GTA4_VK_SB_TSS_TYPES; ++t) {
            if (snap->tss_set[s][t]) snap->tss[s][t] = dev->tss[s][t];
        }
    }
    for (s = 0u; s < GTA4_VK_SB_STREAM_COUNT; ++s) {
        if (snap->stream_set[s]) {
            /* Always refresh offset & stride even when VB handle is unchanged (D-C5). */
            snap->streams_off[s]    = dev->streams_off[s];
            snap->streams_stride[s] = dev->streams_stride[s];
            gta4_vk_sb_assign_com_ref(&snap->streams_vb[s], dev->streams_vb[s], ops);
        }
        if (snap->stream_freq_set[s]) {
            snap->streams_freq[s] = dev->streams_freq[s];
        }
    }
    if (snap->ib_set) {
        gta4_vk_sb_assign_com_ref(&snap->ib_va, dev->ib_va, ops);
    }
    if (snap->decl_set) {
        gta4_vk_sb_assign_com_ref(&snap->decl_va, dev->decl_va, ops);
    }
    if (snap->fvf_set) {
        snap->fvf = dev->fvf;
    }
    if (snap->vs_set) {
        gta4_vk_sb_assign_com_ref(&snap->vs_va, dev->vs_va, ops);
    }
    if (snap->ps_set) {
        gta4_vk_sb_assign_com_ref(&snap->ps_va, dev->ps_va, ops);
    }

    for (w = 0u; w < 4u; ++w) {
        uint64_t vm = snap->vs_f_mask[w];
        while (vm != 0ull) {
            uint32_t bit = (uint32_t)__builtin_ctzll(vm);
            uint32_t reg = w * 64u + bit;
            vm &= vm - 1ull;
            if (reg < GTA4_VK_SB_VS_CONST_F_COUNT) {
                memcpy(snap->vs_f[reg], dev->vs_f[reg], 16u);
            }
        }
        uint64_t pm = snap->ps_f_mask[w];
        while (pm != 0ull) {
            uint32_t bit = (uint32_t)__builtin_ctzll(pm);
            uint32_t reg = w * 64u + bit;
            pm &= pm - 1ull;
            if (reg < GTA4_VK_SB_PS_CONST_F_COUNT) {
                memcpy(snap->ps_f[reg], dev->ps_f[reg], 16u);
            }
        }
    }
    for (i = 0u; i < GTA4_VK_SB_CONST_I_COUNT; ++i) {
        if (snap->vs_i_mask & (uint16_t)(1u << i)) memcpy(snap->vs_i[i], dev->vs_i[i], 16u);
        if (snap->ps_i_mask & (uint16_t)(1u << i)) memcpy(snap->ps_i[i], dev->ps_i[i], 16u);
    }
    for (i = 0u; i < GTA4_VK_SB_CONST_B_COUNT; ++i) {
        if (snap->vs_b_mask & (uint16_t)(1u << i)) snap->vs_b[i] = dev->vs_b[i];
        if (snap->ps_b_mask & (uint16_t)(1u << i)) snap->ps_b[i] = dev->ps_b[i];
    }

    if (snap->vp_set) {
        snap->vp = dev->vp;
    }
    if (snap->scissor_set) {
        snap->scissor     = dev->scissor;
        snap->has_scissor = dev->has_scissor;
    }
    for (i = 0u; i < GTA4_VK_SB_CLIP_COUNT; ++i) {
        if (snap->clip_mask & (uint8_t)(1u << i)) {
            memcpy(snap->clip_planes[i], dev->clip_planes[i], 16u);
        }
    }
    for (w = 0u; w < 5u; ++w) {
        uint64_t xm = snap->xform_mask[w];
        while (xm != 0ull) {
            uint32_t bit = (uint32_t)__builtin_ctzll(xm);
            uint32_t idx = w * 64u + bit;
            xm &= xm - 1ull;
            if (idx < GTA4_VK_SB_XFORM_COUNT) {
                memcpy(snap->transforms[idx], dev->transforms[idx], 64u);
            }
        }
    }
}

/* Initialize mask for D3DSBT_ALL (1), D3DSBT_PIXELSTATE (2), or D3DSBT_VERTEXSTATE (3) and capture. */
GTA4_VK_SB_INLINE void gta4_vk_sb_init_for_type(gta4_vk_sb_snapshot_t *snap,
                                            uint32_t sb_type,
                                            const gta4_vk_sb_device_state_t *dev,
                                            const gta4_vk_sb_ref_ops_t *ops) {
    uint32_t i, s, t;
    if (!snap) return;
    memset(snap, 0, sizeof(*snap));
    snap->sb_type = sb_type;

    if (sb_type == GTA4_VK_SB_TYPE_PIXELSTATE) {
        static const uint8_t kPxRs[] = {
            7,8,9, 14,15,16, 19,20, 23,24,25,26,27, 36,37,38,
            52,53,54,55,56,57,58,59,60, 128,129,130,131,132,133,134,135,
            168, 171, 174,175,176,
            185,186,187,188,189,190,191,192,193,194,195,
            198,199,200,201,202,203,204,205,206,207,208,209
        };
        for (i = 0u; i < (uint32_t)(sizeof(kPxRs) / sizeof(kPxRs[0])); ++i) {
            snap->rs_set[kPxRs[i]] = 1u;
        }
        for (s = 0u; s < 16u; ++s) {
            for (t = 0u; t < GTA4_VK_SB_SAMP_TYPES; ++t) snap->samp_set[s][t] = 1u;
        }
        for (s = 0u; s < GTA4_VK_SB_TSS_STAGES; ++s) {
            for (t = 0u; t < GTA4_VK_SB_TSS_TYPES; ++t) snap->tss_set[s][t] = 1u;
        }
        snap->ps_set       = 1u;
        snap->ps_f_mask[0] = ~0ull;
        snap->ps_f_mask[1] = ~0ull;
        snap->ps_f_mask[2] = ~0ull;
        snap->ps_f_mask[3] = 0x00000000FFFFFFFFull; /* 224 float4 PS constants */
        snap->ps_i_mask    = 0xFFFFu;
        snap->ps_b_mask    = 0xFFFFu;
    } else if (sb_type == GTA4_VK_SB_TYPE_VERTEXSTATE) {
        static const uint8_t kVxRs[] = {
            22, 28,29, 34,35,36,37,38, 48, 136,137, 139,140,141,142,143,
            145,146,147,148, 151,152,153,154,155,156,157,158,159,160,161,162,163,
            165,166,167, 170, 172,173, 178,179,180,181,182,183,184
        };
        for (i = 0u; i < (uint32_t)(sizeof(kVxRs) / sizeof(kVxRs[0])); ++i) {
            snap->rs_set[kVxRs[i]] = 1u;
        }
        for (s = 16u; s < GTA4_VK_SB_SAMP_SLOTS; ++s) {
            for (t = 0u; t < GTA4_VK_SB_SAMP_TYPES; ++t) snap->samp_set[s][t] = 1u;
        }
        for (s = 0u; s < GTA4_VK_SB_TSS_STAGES; ++s) {
            snap->tss_set[s][11] = 1u; /* D3DTSS_TEXCOORDINDEX */
            snap->tss_set[s][24] = 1u; /* D3DTSS_TEXTURETRANSFORMFLAGS */
        }
        for (s = 0u; s < GTA4_VK_SB_STREAM_COUNT; ++s) {
            snap->stream_freq_set[s] = 1u;
        }
        snap->decl_set     = 1u;
        snap->fvf_set      = 1u;
        snap->vs_set       = 1u;
        snap->vs_f_mask[0] = ~0ull;
        snap->vs_f_mask[1] = ~0ull;
        snap->vs_f_mask[2] = ~0ull;
        snap->vs_f_mask[3] = ~0ull; /* 256 float4 VS constants */
        snap->vs_i_mask    = 0xFFFFu;
        snap->vs_b_mask    = 0xFFFFu;
    } else {
        /* D3DSBT_ALL (default) */
        memset(snap->rs_set, 1, sizeof(snap->rs_set));
        memset(snap->samp_set, 1, sizeof(snap->samp_set));
        memset(snap->tss_set, 1, sizeof(snap->tss_set));
        memset(snap->tex_set, 1, sizeof(snap->tex_set));
        memset(snap->stream_set, 1, sizeof(snap->stream_set));
        memset(snap->stream_freq_set, 1, sizeof(snap->stream_freq_set));
        snap->ib_set       = 1u;
        snap->decl_set     = 1u;
        snap->fvf_set      = 1u;
        snap->vs_set       = 1u;
        snap->ps_set       = 1u;
        snap->vp_set       = 1u;
        snap->scissor_set  = 1u;
        snap->clip_mask    = 0x3Fu;
        snap->vs_f_mask[0] = ~0ull;
        snap->vs_f_mask[1] = ~0ull;
        snap->vs_f_mask[2] = ~0ull;
        snap->vs_f_mask[3] = ~0ull;
        snap->ps_f_mask[0] = ~0ull;
        snap->ps_f_mask[1] = ~0ull;
        snap->ps_f_mask[2] = ~0ull;
        snap->ps_f_mask[3] = 0x00000000FFFFFFFFull;
        snap->vs_i_mask    = 0xFFFFu;
        snap->ps_i_mask    = 0xFFFFu;
        snap->vs_b_mask    = 0xFFFFu;
        snap->ps_b_mask    = 0xFFFFu;
        /* Standard D3D9 transforms: VIEW(2), PROJ(3), TEX0..7(16..23), WORLD(256..299) */
        snap->xform_mask[0] = (1ull << 2) | (1ull << 3) | (0xFFull << 16);
        snap->xform_mask[4] = (1ull << (GTA4_VK_SB_XFORM_COUNT - 256u)) - 1ull;
    }

    if (dev) {
        gta4_vk_sb_capture(snap, dev, ops);
    }
}

/* BeginStateBlock recording helpers */
GTA4_VK_SB_INLINE void gta4_vk_sb_begin_record(gta4_vk_sb_snapshot_t *rec,
                                           const gta4_vk_sb_ref_ops_t *ops) {
    if (!rec) return;
    gta4_vk_sb_release_refs(rec, ops);
    memset(rec, 0, sizeof(*rec));
    rec->sb_type = GTA4_VK_SB_TYPE_RECORDED;
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_rs(gta4_vk_sb_snapshot_t *rec, uint32_t state, uint32_t val) {
    if (rec && state < GTA4_VK_SB_RS_COUNT) {
        rec->rs[state]     = val;
        rec->rs_set[state] = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_samp(gta4_vk_sb_snapshot_t *rec, uint32_t stage, uint32_t type, uint32_t val) {
    uint32_t slot = gta4_vk_sb_map_sampler_stage(stage);
    if (rec && slot < GTA4_VK_SB_SAMP_SLOTS && type < GTA4_VK_SB_SAMP_TYPES) {
        rec->samp[slot][type]     = val;
        rec->samp_set[slot][type] = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_tss(gta4_vk_sb_snapshot_t *rec, uint32_t stage, uint32_t type, uint32_t val) {
    if (rec && stage < GTA4_VK_SB_TSS_STAGES && type < GTA4_VK_SB_TSS_TYPES) {
        rec->tss[stage][type]     = val;
        rec->tss_set[stage][type] = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_tex(gta4_vk_sb_snapshot_t *rec,
                                         uint32_t stage,
                                         uint32_t tex_va,
                                         const gta4_vk_sb_ref_ops_t *ops) {
    uint32_t slot = gta4_vk_sb_map_sampler_stage(stage);
    if (rec && slot < GTA4_VK_SB_SAMP_SLOTS) {
        gta4_vk_sb_assign_com_ref(&rec->tex_va[slot], tex_va, ops);
        rec->tex_set[slot] = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_stream(gta4_vk_sb_snapshot_t *rec,
                                            uint32_t stream,
                                            uint32_t vb_va,
                                            uint32_t off,
                                            uint32_t stride,
                                            const gta4_vk_sb_ref_ops_t *ops) {
    if (rec && stream < GTA4_VK_SB_STREAM_COUNT) {
        rec->streams_off[stream]    = off;
        rec->streams_stride[stream] = stride;
        gta4_vk_sb_assign_com_ref(&rec->streams_vb[stream], vb_va, ops);
        rec->stream_set[stream] = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_stream_freq(gta4_vk_sb_snapshot_t *rec, uint32_t stream, uint32_t freq) {
    if (rec && stream < GTA4_VK_SB_STREAM_COUNT) {
        rec->streams_freq[stream]    = freq;
        rec->stream_freq_set[stream] = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_ib(gta4_vk_sb_snapshot_t *rec,
                                        uint32_t ib_va,
                                        const gta4_vk_sb_ref_ops_t *ops) {
    if (rec) {
        gta4_vk_sb_assign_com_ref(&rec->ib_va, ib_va, ops);
        rec->ib_set = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_vdecl(gta4_vk_sb_snapshot_t *rec,
                                           uint32_t decl_va,
                                           const gta4_vk_sb_ref_ops_t *ops) {
    if (rec) {
        gta4_vk_sb_assign_com_ref(&rec->decl_va, decl_va, ops);
        rec->decl_set = 1u;
        if (decl_va != 0u) {
            rec->fvf     = 0u;
            rec->fvf_set = 1u;
        }
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_fvf(gta4_vk_sb_snapshot_t *rec,
                                         uint32_t fvf,
                                         uint32_t resolved_decl_va,
                                         const gta4_vk_sb_ref_ops_t *ops) {
    if (rec) {
        rec->fvf     = fvf;
        rec->fvf_set = 1u;
        if (fvf != 0u && resolved_decl_va != 0u) {
            gta4_vk_sb_assign_com_ref(&rec->decl_va, resolved_decl_va, ops);
            rec->decl_set = 1u;
        }
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_vs(gta4_vk_sb_snapshot_t *rec,
                                        uint32_t vs_va,
                                        const gta4_vk_sb_ref_ops_t *ops) {
    if (rec) {
        gta4_vk_sb_assign_com_ref(&rec->vs_va, vs_va, ops);
        rec->vs_set = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_ps(gta4_vk_sb_snapshot_t *rec,
                                        uint32_t ps_va,
                                        const gta4_vk_sb_ref_ops_t *ops) {
    if (rec) {
        gta4_vk_sb_assign_com_ref(&rec->ps_va, ps_va, ops);
        rec->ps_set = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_const_f(gta4_vk_sb_snapshot_t *rec,
                                             int is_ps,
                                             uint32_t start,
                                             const float *data,
                                             uint32_t cnt) {
    uint32_t cap = is_ps ? GTA4_VK_SB_PS_CONST_F_COUNT : GTA4_VK_SB_VS_CONST_F_COUNT;
    uint32_t i;
    if (!rec || !data || cnt == 0u || start >= cap) return;
    if (cnt > cap - start) cnt = cap - start;
    for (i = 0u; i < cnt; ++i) {
        uint32_t r = start + i;
        if (is_ps) {
            memcpy(rec->ps_f[r], data + i * 4u, 16u);
            rec->ps_f_mask[r >> 6] |= (1ull << (r & 63u));
        } else {
            memcpy(rec->vs_f[r], data + i * 4u, 16u);
            rec->vs_f_mask[r >> 6] |= (1ull << (r & 63u));
        }
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_const_i(gta4_vk_sb_snapshot_t *rec,
                                             int is_ps,
                                             uint32_t start,
                                             const int32_t *data,
                                             uint32_t cnt) {
    uint32_t i;
    if (!rec || !data || cnt == 0u || start >= GTA4_VK_SB_CONST_I_COUNT) return;
    if (cnt > GTA4_VK_SB_CONST_I_COUNT - start) cnt = GTA4_VK_SB_CONST_I_COUNT - start;
    for (i = 0u; i < cnt; ++i) {
        uint32_t r = start + i;
        if (is_ps) {
            memcpy(rec->ps_i[r], data + i * 4u, 16u);
            rec->ps_i_mask |= (uint16_t)(1u << r);
        } else {
            memcpy(rec->vs_i[r], data + i * 4u, 16u);
            rec->vs_i_mask |= (uint16_t)(1u << r);
        }
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_const_b(gta4_vk_sb_snapshot_t *rec,
                                             int is_ps,
                                             uint32_t start,
                                             const uint32_t *data,
                                             uint32_t cnt) {
    uint32_t i;
    if (!rec || !data || cnt == 0u || start >= GTA4_VK_SB_CONST_B_COUNT) return;
    if (cnt > GTA4_VK_SB_CONST_B_COUNT - start) cnt = GTA4_VK_SB_CONST_B_COUNT - start;
    for (i = 0u; i < cnt; ++i) {
        uint32_t r = start + i;
        if (is_ps) {
            rec->ps_b[r]    = data[i];
            rec->ps_b_mask |= (uint16_t)(1u << r);
        } else {
            rec->vs_b[r]    = data[i];
            rec->vs_b_mask |= (uint16_t)(1u << r);
        }
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_vp(gta4_vk_sb_snapshot_t *rec, const gta4_vk_sb_viewport_t *vp) {
    if (rec && vp) {
        rec->vp     = *vp;
        rec->vp_set = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_scissor(gta4_vk_sb_snapshot_t *rec,
                                             const gta4_vk_sb_rect_t *sc,
                                             uint8_t has_scissor) {
    if (rec && sc) {
        rec->scissor     = *sc;
        rec->has_scissor = has_scissor;
        rec->scissor_set = 1u;
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_clip(gta4_vk_sb_snapshot_t *rec, uint32_t idx, const float plane[4]) {
    if (rec && plane && idx < GTA4_VK_SB_CLIP_COUNT) {
        memcpy(rec->clip_planes[idx], plane, 16u);
        rec->clip_mask |= (uint8_t)(1u << idx);
    }
}

GTA4_VK_SB_INLINE void gta4_vk_sb_record_xform(gta4_vk_sb_snapshot_t *rec, uint32_t state, const float mat[16]) {
    if (rec && mat && state < GTA4_VK_SB_XFORM_COUNT) {
        memcpy(rec->transforms[state], mat, 64u);
        rec->xform_mask[state >> 6] |= (1ull << (state & 63u));
    }
}

/* Apply snapshot to target device state (producer mirror or consumer active state). */
GTA4_VK_SB_INLINE void gta4_vk_sb_apply(const gta4_vk_sb_snapshot_t *snap,
                                    gta4_vk_sb_device_state_t *dev,
                                    const gta4_vk_sb_ref_ops_t *bind_ops,
                                    gta4_vk_sb_dirty_out_t *dirty_out) {
    uint32_t i, s, t, w;
    gta4_vk_sb_dirty_out_t d;
    memset(&d, 0, sizeof(d));
    if (!snap || !dev) {
        if (dirty_out) *dirty_out = d;
        return;
    }

    for (i = 0u; i < GTA4_VK_SB_RS_COUNT; ++i) {
        if (snap->rs_set[i]) dev->rs[i] = snap->rs[i];
    }
    for (s = 0u; s < GTA4_VK_SB_SAMP_SLOTS; ++s) {
        for (t = 0u; t < GTA4_VK_SB_SAMP_TYPES; ++t) {
            if (snap->samp_set[s][t] && dev->samp[s][t] != snap->samp[s][t]) {
                dev->samp[s][t] = snap->samp[s][t];
                d.samp_dirty_mask     |= (1u << s);
                d.tex_samp_dirty_mask |= (1u << s);
            }
        }
        if (snap->tex_set[s]) {
            if (dev->tex_va[s] != snap->tex_va[s]) {
                d.tex_samp_dirty_mask |= (1u << s);
            }
            gta4_vk_sb_bind_device_slot(&dev->tex_va[s], snap->tex_va[s], bind_ops);
        }
    }
    for (s = 0u; s < GTA4_VK_SB_TSS_STAGES; ++s) {
        for (t = 0u; t < GTA4_VK_SB_TSS_TYPES; ++t) {
            if (snap->tss_set[s][t] && dev->tss[s][t] != snap->tss[s][t]) {
                dev->tss[s][t] = snap->tss[s][t];
                if (t == 24u) d.tex_samp_dirty_mask |= (1u << s);
            }
        }
    }
    for (s = 0u; s < GTA4_VK_SB_STREAM_COUNT; ++s) {
        if (snap->stream_set[s]) {
            dev->streams_off[s]    = snap->streams_off[s];
            dev->streams_stride[s] = snap->streams_stride[s];
            gta4_vk_sb_bind_device_slot(&dev->streams_vb[s], snap->streams_vb[s], bind_ops);
        }
        if (snap->stream_freq_set[s]) {
            dev->streams_freq[s] = snap->streams_freq[s];
        }
    }
    if (snap->ib_set) {
        gta4_vk_sb_bind_device_slot(&dev->ib_va, snap->ib_va, bind_ops);
    }
    if (snap->decl_set) {
        gta4_vk_sb_bind_device_slot(&dev->decl_va, snap->decl_va, bind_ops);
        if (snap->decl_va != 0u && !snap->fvf_set) {
            dev->fvf = 0u;
        }
    }
    if (snap->fvf_set) {
        dev->fvf = snap->fvf;
    }
    if (snap->vs_set) {
        gta4_vk_sb_bind_device_slot(&dev->vs_va, snap->vs_va, bind_ops);
    }
    if (snap->ps_set) {
        gta4_vk_sb_bind_device_slot(&dev->ps_va, snap->ps_va, bind_ops);
    }

    for (w = 0u; w < 4u; ++w) {
        uint64_t vm = snap->vs_f_mask[w];
        while (vm != 0ull) {
            uint32_t bit = (uint32_t)__builtin_ctzll(vm);
            uint32_t reg = w * 64u + bit;
            vm &= vm - 1ull;
            if (reg < GTA4_VK_SB_VS_CONST_F_COUNT) {
                memcpy(dev->vs_f[reg], snap->vs_f[reg], 16u);
                if (reg + 1u > d.vs_f_hi) d.vs_f_hi = reg + 1u;
                d.vs_c_dirty = 1u;
            }
        }
        uint64_t pm = snap->ps_f_mask[w];
        while (pm != 0ull) {
            uint32_t bit = (uint32_t)__builtin_ctzll(pm);
            uint32_t reg = w * 64u + bit;
            pm &= pm - 1ull;
            if (reg < GTA4_VK_SB_PS_CONST_F_COUNT) {
                memcpy(dev->ps_f[reg], snap->ps_f[reg], 16u);
                if (reg + 1u > d.ps_f_hi) d.ps_f_hi = reg + 1u;
                d.ps_c_dirty = 1u;
            }
        }
    }
    for (i = 0u; i < GTA4_VK_SB_CONST_I_COUNT; ++i) {
        if (snap->vs_i_mask & (uint16_t)(1u << i)) {
            memcpy(dev->vs_i[i], snap->vs_i[i], 16u);
            d.vs_i_used  = 1u;
            d.vs_c_dirty = 1u;
        }
        if (snap->ps_i_mask & (uint16_t)(1u << i)) {
            memcpy(dev->ps_i[i], snap->ps_i[i], 16u);
            d.ps_i_used  = 1u;
            d.ps_c_dirty = 1u;
        }
    }
    for (i = 0u; i < GTA4_VK_SB_CONST_B_COUNT; ++i) {
        if (snap->vs_b_mask & (uint16_t)(1u << i)) dev->vs_b[i] = snap->vs_b[i];
        if (snap->ps_b_mask & (uint16_t)(1u << i)) dev->ps_b[i] = snap->ps_b[i];
    }

    if (snap->vp_set) {
        dev->vp = snap->vp;
    }
    if (snap->scissor_set) {
        dev->scissor     = snap->scissor;
        dev->has_scissor = snap->has_scissor;
    }
    for (i = 0u; i < GTA4_VK_SB_CLIP_COUNT; ++i) {
        if (snap->clip_mask & (uint8_t)(1u << i)) {
            memcpy(dev->clip_planes[i], snap->clip_planes[i], 16u);
            d.vs_c_dirty = 1u;
        }
    }
    for (w = 0u; w < 5u; ++w) {
        uint64_t xm = snap->xform_mask[w];
        while (xm != 0ull) {
            uint32_t bit = (uint32_t)__builtin_ctzll(xm);
            uint32_t idx = w * 64u + bit;
            xm &= xm - 1ull;
            if (idx < GTA4_VK_SB_XFORM_COUNT) {
                memcpy(dev->transforms[idx], snap->transforms[idx], 64u);
            }
        }
    }

    if (dirty_out) *dirty_out = d;
}

/* Create an immutable heap clone for SPSC VKS_APPLY_SB, retaining its own COM refs. */
GTA4_VK_SB_INLINE gta4_vk_sb_snapshot_t *gta4_vk_sb_clone_for_spsc(const gta4_vk_sb_snapshot_t *src,
                                                               const gta4_vk_sb_ref_ops_t *ops) {
    gta4_vk_sb_snapshot_t *clone;
    if (!src) return NULL;
    clone = (gta4_vk_sb_snapshot_t *)malloc(sizeof(gta4_vk_sb_snapshot_t));
    if (!clone) return NULL;
    memcpy(clone, src, sizeof(gta4_vk_sb_snapshot_t));
    gta4_vk_sb_retain_refs(clone, ops);
    return clone;
}

/* Consumer-side cleanup after applying an SPSC snapshot clone. */
GTA4_VK_SB_INLINE void gta4_vk_sb_destroy_spsc_clone(gta4_vk_sb_snapshot_t *clone,
                                                 const gta4_vk_sb_ref_ops_t *ops) {
    if (!clone) return;
    gta4_vk_sb_release_refs(clone, ops);
    free(clone);
}

#ifdef __cplusplus
}
#endif

#endif /* GTA4_VULKAN_SB_SNAPSHOT_H */
