/*
 * runtime/d3d9_bridge/d3d9_ctab.c
 *
 * Real Direct3D 9 shader bytecode CTAB constant table parser &
 * ID3DXConstantTable COM implementation (27 vtable slots, exact __stdcall).
 *
 * Parses:
 *   - DX9 shader version token (0xFFFE???? VS / 0xFFFF???? PS)
 *   - D3DSIO_COMMENT ((tok & 0xFFFF) == 0xFFFE, dwords = (tok >> 16) & 0x7FFF)
 *   - FourCC 'CTAB' (0x42415443)
 *   - D3DXSHADER_CONSTANTTABLE (28 bytes)
 *   - D3DXSHADER_CONSTANTINFO (20 bytes)
 *   - D3DXSHADER_TYPEINFO (16 bytes) + nested D3DXSHADER_STRUCTMEMBERINFO (8 bytes)
 */
#include "d3d9_ctab.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GTA4_S_OK         0x00000000u
#define GTA4_E_FAIL       0x80004005u
#define GTA4_E_INVALIDARG 0x80070057u

/* SIMD matrix transpose helpers from runtime/d3d9_bridge/d3dx9_c_bridge.cpp (DirectXMath) */
extern void gta4_d3dx9_matrix_transpose(void *out, const void *m);
extern void gta4_d3dx9_matrix_transpose_array(void *out, const void *src, uint32_t count);

/* D3DXREGISTER_SET */
#define GTA4_D3DXRS_BOOL     0u
#define GTA4_D3DXRS_INT4     1u
#define GTA4_D3DXRS_FLOAT4   2u
#define GTA4_D3DXRS_SAMPLER  3u

/* D3DXPARAMETER_CLASS */
#define GTA4_D3DXPC_SCALAR         0u
#define GTA4_D3DXPC_VECTOR         1u
#define GTA4_D3DXPC_MATRIX_ROWS    2u
#define GTA4_D3DXPC_MATRIX_COLUMNS 3u
#define GTA4_D3DXPC_OBJECT         4u
#define GTA4_D3DXPC_STRUCT         5u

#define GTA4_CTAB_MAX_TABLES       8192u
#define GTA4_CTAB_MAX_NODES        512u
#define GTA4_CTAB_MAX_SCAN_DWORDS  65536u

typedef struct {
    uint32_t name_va;          /* guest VA of NUL-terminated name inside ctab_buf_va */
    char     name[96];         /* host copy for fast lookup */
    uint32_t reg_set;          /* D3DXREGISTER_SET */
    uint32_t reg_index;        /* starting register */
    uint32_t reg_count;        /* number of registers */
    uint32_t pclass;           /* D3DXPARAMETER_CLASS */
    uint32_t ptype;            /* D3DXPARAMETER_TYPE */
    uint32_t rows;
    uint32_t cols;
    uint32_t elements;         /* >= 1 */
    uint32_t struct_members;
    uint32_t bytes;
    uint32_t default_val_va;   /* guest VA inside ctab_buf_va, or 0 */
    int32_t  parent_idx;       /* -1 for top-level constant */
    int32_t  first_child_idx;  /* first struct member node index, or -1 */
    int32_t  elem_stride_regs; /* registers per array element */
    uint32_t handle_va;        /* unique non-NULL guest VA handle */
} ctab_node_t;

typedef struct {
    int          in_use;
    uint32_t     ref_count;
    uint32_t     is_ps;
    uint32_t     version;
    uint32_t     creator_va;
    uint32_t     target_va;
    uint32_t     flags;
    uint32_t     top_count;    /* number of top-level constants */
    uint32_t     ctab_buf_va;  /* guest copy of raw CTAB block (after 'CTAB' FourCC) */
    uint32_t     ctab_buf_sz;  /* byte size of raw CTAB block */
    uint32_t     handle_base;  /* guest array of uint32_t node indices (unique handles) */
    uint32_t     handle_cap;
    ctab_node_t *nodes;
    uint32_t     node_count;
    uint32_t     node_cap;
} ctab_table_t;

static pthread_mutex_t g_ctab_lock = PTHREAD_MUTEX_INITIALIZER;
static ctab_table_t    g_ctab_tables[GTA4_CTAB_MAX_TABLES];
static uint32_t        g_ctab_free_vas[GTA4_CTAB_MAX_TABLES];
static uint32_t        g_ctab_free_va_cnt = 0;
static uint32_t        g_vtbl_ctab = 0;

/* Diagnostic stats */
static uint32_t g_ctab_stat_tables    = 0;
static uint32_t g_ctab_stat_freed     = 0;
static uint32_t g_ctab_stat_vs_tables = 0;
static uint32_t g_ctab_stat_ps_tables = 0;
static uint32_t g_ctab_stat_constants = 0;
static uint32_t g_ctab_stat_lookups   = 0;
static uint32_t g_ctab_stat_hits      = 0;
static uint32_t g_ctab_stat_sets      = 0;

static inline uint16_t le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int32_t ctab_alloc_node(ctab_table_t *t) {
    if (t->node_count >= t->node_cap) {
        if (t->node_cap >= GTA4_CTAB_MAX_NODES) return -1;
        uint32_t new_cap = t->node_cap ? t->node_cap * 2u : 32u;
        if (new_cap > GTA4_CTAB_MAX_NODES) new_cap = GTA4_CTAB_MAX_NODES;
        ctab_node_t *nn = (ctab_node_t *)realloc(t->nodes, new_cap * sizeof(ctab_node_t));
        if (!nn) return -1;
        t->nodes = nn;
        t->node_cap = new_cap;
    }
    int32_t idx = (int32_t)t->node_count++;
    memset(&t->nodes[idx], 0, sizeof(ctab_node_t));
    t->nodes[idx].parent_idx = -1;
    t->nodes[idx].first_child_idx = -1;
    t->nodes[idx].handle_va = t->handle_base + (uint32_t)idx * 4u;
    if ((uint32_t)idx < t->handle_cap) {
        wr32(t->nodes[idx].handle_va, (uint32_t)idx);
    }
    return idx;
}

static uint32_t compute_type_bytes(const uint8_t *base, uint32_t sz, uint32_t type_off, int depth) {
    if (depth > 8 || type_off + 16u > sz) return 0;
    uint16_t pclass   = le16(base + type_off + 0);
    uint16_t rows     = le16(base + type_off + 4);
    uint16_t cols     = le16(base + type_off + 6);
    uint16_t elements = le16(base + type_off + 8);
    uint16_t members  = le16(base + type_off + 10);
    uint32_t mem_off  = le32(base + type_off + 12);
    uint32_t elem_cnt = elements ? (uint32_t)elements : 1u;

    if (pclass == GTA4_D3DXPC_STRUCT && members > 0 && mem_off + (uint32_t)members * 8u <= sz) {
        uint32_t sum = 0;
        for (uint16_t m = 0; m < members; ++m) {
            uint32_t m_type = le32(base + mem_off + (uint32_t)m * 8u + 4u);
            sum += compute_type_bytes(base, sz, m_type, depth + 1);
        }
        return sum * elem_cnt;
    }
    if (pclass == GTA4_D3DXPC_OBJECT) {
        return 4u * elem_cnt;
    }
    uint32_t r = rows ? (uint32_t)rows : 1u;
    uint32_t c = cols ? (uint32_t)cols : 1u;
    return r * c * 4u * elem_cnt;
}

static uint32_t compute_type_regs(const uint8_t *base, uint32_t sz, uint32_t type_off, int depth) {
    if (depth > 8 || type_off + 16u > sz) return 1u;
    uint16_t pclass   = le16(base + type_off + 0);
    uint16_t rows     = le16(base + type_off + 4);
    uint16_t cols     = le16(base + type_off + 6);
    uint16_t elements = le16(base + type_off + 8);
    uint16_t members  = le16(base + type_off + 10);
    uint32_t mem_off  = le32(base + type_off + 12);
    uint32_t elem_cnt = elements ? (uint32_t)elements : 1u;

    if (pclass == GTA4_D3DXPC_STRUCT && members > 0 && mem_off + (uint32_t)members * 8u <= sz) {
        uint32_t sum = 0;
        for (uint16_t m = 0; m < members; ++m) {
            uint32_t m_type = le32(base + mem_off + (uint32_t)m * 8u + 4u);
            sum += compute_type_regs(base, sz, m_type, depth + 1);
        }
        return (sum ? sum : 1u) * elem_cnt;
    }
    if (pclass == GTA4_D3DXPC_MATRIX_ROWS) {
        return (rows ? (uint32_t)rows : 1u) * elem_cnt;
    }
    if (pclass == GTA4_D3DXPC_MATRIX_COLUMNS) {
        return (cols ? (uint32_t)cols : 1u) * elem_cnt;
    }
    return elem_cnt;
}

static void populate_node_from_type(ctab_table_t *t, int32_t node_idx,
                                    const uint8_t *base, uint32_t sz,
                                    uint32_t type_off, int depth) {
    if (depth > 6 || type_off + 16u > sz) return;

    uint16_t pclass   = le16(base + type_off + 0);
    uint16_t ptype    = le16(base + type_off + 2);
    uint16_t rows     = le16(base + type_off + 4);
    uint16_t cols     = le16(base + type_off + 6);
    uint16_t elements = le16(base + type_off + 8);
    uint16_t members  = le16(base + type_off + 10);
    uint32_t mem_off  = le32(base + type_off + 12);
    uint32_t elem_cnt = elements ? (uint32_t)elements : 1u;

    t->nodes[node_idx].pclass         = pclass;
    t->nodes[node_idx].ptype          = ptype;
    t->nodes[node_idx].rows           = rows;
    t->nodes[node_idx].cols           = cols;
    t->nodes[node_idx].elements       = elem_cnt;
    t->nodes[node_idx].struct_members = members;
    t->nodes[node_idx].bytes          = compute_type_bytes(base, sz, type_off, 0);

    uint32_t total_regs = t->nodes[node_idx].reg_count;
    if (elem_cnt > 1 && total_regs >= elem_cnt) {
        t->nodes[node_idx].elem_stride_regs = (int32_t)(total_regs / elem_cnt);
    } else {
        uint32_t per = compute_type_regs(base, sz, type_off, 0) / elem_cnt;
        t->nodes[node_idx].elem_stride_regs = (int32_t)(per ? per : 1u);
    }

    if (pclass == GTA4_D3DXPC_STRUCT && members > 0 && mem_off + (uint32_t)members * 8u <= sz) {
        int32_t first_child = -1;
        uint32_t cur_reg = t->nodes[node_idx].reg_index;
        uint32_t parent_reg_set = t->nodes[node_idx].reg_set;

        for (uint16_t m = 0; m < members; ++m) {
            int32_t ci = ctab_alloc_node(t);
            if (ci < 0) break;
            if (first_child < 0) first_child = ci;
            uint32_t m_name_off = le32(base + mem_off + (uint32_t)m * 8u + 0u);
            uint32_t m_type_off = le32(base + mem_off + (uint32_t)m * 8u + 4u);
            uint32_t m_regs     = compute_type_regs(base, sz, m_type_off, 0);

            t->nodes[ci].parent_idx = node_idx;
            t->nodes[ci].reg_set    = parent_reg_set;
            t->nodes[ci].reg_index  = cur_reg;
            t->nodes[ci].reg_count  = m_regs;
            if (m_name_off < sz) {
                t->nodes[ci].name_va = t->ctab_buf_va + m_name_off;
                gta4_read_cstr(t->nodes[ci].name_va, t->nodes[ci].name, sizeof(t->nodes[ci].name));
            }
            cur_reg += m_regs;
        }
        t->nodes[node_idx].first_child_idx = first_child;

        if (first_child >= 0) {
            for (uint16_t m = 0; m < members; ++m) {
                int32_t ci = first_child + (int32_t)m;
                if ((uint32_t)ci >= t->node_count) break;
                uint32_t m_type_off = le32(base + mem_off + (uint32_t)m * 8u + 4u);
                populate_node_from_type(t, ci, base, sz, m_type_off, depth + 1);
            }
        }
    }
}

static ctab_table_t *ctab_from_self(uint32_t self_va) {
    if (!self_va) return NULL;
    uint32_t slot = rd32(self_va + 4u);
    if (slot >= GTA4_CTAB_MAX_TABLES) return NULL;
    if (!g_ctab_tables[slot].in_use) return NULL;
    return &g_ctab_tables[slot];
}

static int32_t ctab_find_child_by_name(ctab_table_t *t, int32_t parent_idx, const char *name, size_t nlen) {
    if (nlen > 0 && name[0] == '$') {
        name++;
        nlen--;
    }
    if (parent_idx < 0) {
        for (uint32_t i = 0; i < t->top_count && i < t->node_count; ++i) {
            const char *cn = t->nodes[i].name;
            if (cn[0] == '$') cn++;
            if (strlen(cn) == nlen && memcmp(cn, name, nlen) == 0) {
                return (int32_t)i;
            }
        }
        return -1;
    }
    ctab_node_t *p = &t->nodes[parent_idx];
    if (p->first_child_idx < 0) return -1;
    for (uint32_t i = 0; i < p->struct_members; ++i) {
        int32_t ci = p->first_child_idx + (int32_t)i;
        if ((uint32_t)ci >= t->node_count) break;
        const char *cn = t->nodes[ci].name;
        if (strlen(cn) == nlen && memcmp(cn, name, nlen) == 0) {
            return ci;
        }
    }
    return -1;
}

static int32_t ctab_get_or_make_element(ctab_table_t *t, int32_t parent_idx, uint32_t elem_idx) {
    if (parent_idx < 0 || (uint32_t)parent_idx >= t->node_count) return -1;
    ctab_node_t *p = &t->nodes[parent_idx];
    if (elem_idx >= p->elements) return -1;
    if (p->elements <= 1 && elem_idx == 0) return parent_idx;

    uint32_t target_reg = p->reg_index + elem_idx * (uint32_t)(p->elem_stride_regs > 0 ? p->elem_stride_regs : 1);
    for (uint32_t i = t->top_count; i < t->node_count; ++i) {
        if (t->nodes[i].parent_idx == parent_idx &&
            t->nodes[i].reg_index == target_reg &&
            t->nodes[i].elements == 1 &&
            t->nodes[i].name_va == p->name_va) {
            return (int32_t)i;
        }
    }

    ctab_node_t copy = *p;
    int32_t ni = ctab_alloc_node(t);
    if (ni < 0) return parent_idx;
    ctab_node_t *n = &t->nodes[ni];
    uint32_t saved_handle = n->handle_va;
    *n = copy;
    n->handle_va = saved_handle;
    n->parent_idx = parent_idx;
    n->first_child_idx = -1;
    n->reg_index = target_reg;
    n->reg_count = (uint32_t)(copy.elem_stride_regs > 0 ? copy.elem_stride_regs : 1);
    n->elements = 1u;
    if (copy.elements > 0) n->bytes = copy.bytes / copy.elements;
    return ni;
}

static int32_t ctab_lookup_path(ctab_table_t *t, int32_t parent_idx, const char *path) {
    if (!path || !path[0]) return -1;
    int32_t cur = parent_idx;
    const char *p = path;
    while (*p) {
        if (*p == '.') { p++; continue; }
        const char *seg_start = p;
        while (*p && *p != '.' && *p != '[') p++;
        size_t seg_len = (size_t)(p - seg_start);
        if (seg_len > 0) {
            cur = ctab_find_child_by_name(t, cur, seg_start, seg_len);
            if (cur < 0) return -1;
        }
        while (*p == '[') {
            p++;
            char *endp = NULL;
            unsigned long idx = strtoul(p, &endp, 10);
            if (!endp || *endp != ']') return -1;
            p = endp + 1;
            cur = ctab_get_or_make_element(t, cur, (uint32_t)idx);
            if (cur < 0) return -1;
        }
    }
    return cur;
}

static int32_t ctab_resolve_handle(ctab_table_t *t, uint32_t h) {
    if (!t || h == 0) return -1;
    if (h >= t->handle_base && h < t->handle_base + t->handle_cap * 4u &&
        ((h - t->handle_base) & 3u) == 0) {
        uint32_t idx = (h - t->handle_base) >> 2;
        if (idx < t->node_count) return (int32_t)idx;
    }
    if (h >= 0x10000u) {
        char name[128];
        gta4_read_cstr(h, name, sizeof(name));
        return ctab_lookup_path(t, -1, name);
    }
    return -1;
}

/* ============================================================================
 * ID3DXConstantTable COM methods (27 slots, __stdcall)
 * ============================================================================ */
static void ctab_QueryInterface(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), ppv = GTA4_ARG(c, 2);
    if (ppv) {
        wr32(ppv, self);
        pthread_mutex_lock(&g_ctab_lock);
        ctab_table_t *t = ctab_from_self(self);
        if (t) t->ref_count++;
        pthread_mutex_unlock(&g_ctab_lock);
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}

static void ctab_AddRef(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t r = 2u;
    pthread_mutex_lock(&g_ctab_lock);
    ctab_table_t *t = ctab_from_self(self);
    if (t) r = ++t->ref_count;
    pthread_mutex_unlock(&g_ctab_lock);
    GTA4_RET_STDCALL(c, 1, r);
}

static void ctab_Release(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t r = 0;
    ctab_node_t *nodes_to_free = NULL;
    uint32_t ctab_va_to_free = 0;
    uint32_t handle_va_to_free = 0;

    pthread_mutex_lock(&g_ctab_lock);
    ctab_table_t *t = ctab_from_self(self);
    if (t && t->ref_count > 0u) {
        r = --t->ref_count;
        if (r == 0u) {
            nodes_to_free     = t->nodes;
            ctab_va_to_free   = t->ctab_buf_va;
            handle_va_to_free = t->handle_base;
            memset(t, 0, sizeof(*t));
            wr32(self + 4u, 0xFFFFFFFFu);
            if (g_ctab_free_va_cnt < GTA4_CTAB_MAX_TABLES) {
                g_ctab_free_vas[g_ctab_free_va_cnt++] = self;
            }
            g_ctab_stat_freed++;
        }
    }
    pthread_mutex_unlock(&g_ctab_lock);

    if (nodes_to_free)     free(nodes_to_free);
    if (ctab_va_to_free)   gta4_heap_free(ctab_va_to_free);
    if (handle_va_to_free) gta4_heap_free(handle_va_to_free);

    GTA4_RET_STDCALL(c, 1, r);
}

static void ctab_GetBufferPointer(CPU *c) {
    pthread_mutex_lock(&g_ctab_lock);
    ctab_table_t *t = ctab_from_self(GTA4_ARG(c, 0));
    uint32_t va = t ? t->ctab_buf_va : 0u;
    pthread_mutex_unlock(&g_ctab_lock);
    GTA4_RET_STDCALL(c, 1, va);
}

static void ctab_GetBufferSize(CPU *c) {
    pthread_mutex_lock(&g_ctab_lock);
    ctab_table_t *t = ctab_from_self(GTA4_ARG(c, 0));
    uint32_t sz = t ? t->ctab_buf_sz : 0u;
    pthread_mutex_unlock(&g_ctab_lock);
    GTA4_RET_STDCALL(c, 1, sz);
}

static void ctab_GetDesc(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t desc_va = GTA4_ARG(c, 1);
    if (!desc_va) {
        GTA4_RET_STDCALL(c, 2, GTA4_E_INVALIDARG);
        return;
    }
    pthread_mutex_lock(&g_ctab_lock);
    ctab_table_t *t = ctab_from_self(self);
    if (!t) {
        pthread_mutex_unlock(&g_ctab_lock);
        GTA4_RET_STDCALL(c, 2, GTA4_E_INVALIDARG);
        return;
    }
    uint32_t creator_va = t->creator_va;
    uint32_t version    = t->version;
    uint32_t top_count  = t->top_count;
    pthread_mutex_unlock(&g_ctab_lock);

    wr32(desc_va + 0u, creator_va);
    wr32(desc_va + 4u, version);
    wr32(desc_va + 8u, top_count);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void ctab_GetConstantDesc(CPU *c) {
    uint32_t self     = GTA4_ARG(c, 0);
    uint32_t h        = GTA4_ARG(c, 1);
    uint32_t desc_va  = GTA4_ARG(c, 2);
    uint32_t count_va = GTA4_ARG(c, 3);
    pthread_mutex_lock(&g_ctab_lock);
    ctab_table_t *t = ctab_from_self(self);
    if (!t) {
        pthread_mutex_unlock(&g_ctab_lock);
        GTA4_RET_STDCALL(c, 4, GTA4_E_INVALIDARG);
        return;
    }
    int32_t idx = ctab_resolve_handle(t, h);
    if (idx < 0) {
        pthread_mutex_unlock(&g_ctab_lock);
        if (count_va) wr32(count_va, 0u);
        GTA4_RET_STDCALL(c, 4, GTA4_E_INVALIDARG);
        return;
    }
    ctab_node_t node = t->nodes[idx];
    pthread_mutex_unlock(&g_ctab_lock);

    uint32_t cap = count_va ? rd32(count_va) : 1u;
    if (count_va) wr32(count_va, 1u);
    if (desc_va && cap >= 1u) {
        wr32(desc_va + 0x00u, node.name_va);
        wr32(desc_va + 0x04u, node.reg_set);
        wr32(desc_va + 0x08u, node.reg_index);
        wr32(desc_va + 0x0Cu, node.reg_count);
        wr32(desc_va + 0x10u, node.pclass);
        wr32(desc_va + 0x14u, node.ptype);
        wr32(desc_va + 0x18u, node.rows);
        wr32(desc_va + 0x1Cu, node.cols);
        wr32(desc_va + 0x20u, node.elements);
        wr32(desc_va + 0x24u, node.struct_members);
        wr32(desc_va + 0x28u, node.bytes);
        wr32(desc_va + 0x2Cu, node.default_val_va);
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

static void ctab_GetSamplerIndex(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t h    = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_ctab_lock);
    ctab_table_t *t = ctab_from_self(self);
    int32_t idx = ctab_resolve_handle(t, h);
    uint32_t res = (idx >= 0 && t->nodes[idx].reg_set == GTA4_D3DXRS_SAMPLER)
                   ? t->nodes[idx].reg_index : 0xFFFFFFFFu;
    pthread_mutex_unlock(&g_ctab_lock);
    GTA4_RET_STDCALL(c, 2, res);
}

static void ctab_GetConstant(CPU *c) {
    uint32_t self     = GTA4_ARG(c, 0);
    uint32_t h_parent = GTA4_ARG(c, 1);
    uint32_t index    = GTA4_ARG(c, 2);
    uint32_t res = 0;
    pthread_mutex_lock(&g_ctab_lock);
    ctab_table_t *t = ctab_from_self(self);
    if (t) {
        if (h_parent == 0) {
            if (index < t->top_count && index < t->node_count) {
                res = t->nodes[index].handle_va;
            }
        } else {
            int32_t pidx = ctab_resolve_handle(t, h_parent);
            if (pidx >= 0) {
                ctab_node_t *p = &t->nodes[pidx];
                if (p->first_child_idx >= 0 && index < p->struct_members) {
                    int32_t ci = p->first_child_idx + (int32_t)index;
                    if ((uint32_t)ci < t->node_count) res = t->nodes[ci].handle_va;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_ctab_lock);
    GTA4_RET_STDCALL(c, 3, res);
}

static void ctab_GetConstantByName(CPU *c) {
    uint32_t self     = GTA4_ARG(c, 0);
    uint32_t h_parent = GTA4_ARG(c, 1);
    uint32_t name_va  = GTA4_ARG(c, 2);
    __atomic_fetch_add(&g_ctab_stat_lookups, 1u, __ATOMIC_RELAXED);
    uint32_t res = 0;
    if (name_va) {
        char name[128];
        gta4_read_cstr(name_va, name, sizeof(name));
        pthread_mutex_lock(&g_ctab_lock);
        ctab_table_t *t = ctab_from_self(self);
        if (t) {
            int32_t pidx = (h_parent != 0) ? ctab_resolve_handle(t, h_parent) : -1;
            if (h_parent == 0 || pidx >= 0) {
                int32_t idx = ctab_lookup_path(t, pidx, name);
                if (idx >= 0) {
                    res = t->nodes[idx].handle_va;
                    __atomic_fetch_add(&g_ctab_stat_hits, 1u, __ATOMIC_RELAXED);
                }
            }
        }
        pthread_mutex_unlock(&g_ctab_lock);
    }
    GTA4_RET_STDCALL(c, 3, res);
}

static void ctab_GetConstantElement(CPU *c) {
    uint32_t self     = GTA4_ARG(c, 0);
    uint32_t h_parent = GTA4_ARG(c, 1);
    uint32_t elem_idx = GTA4_ARG(c, 2);
    uint32_t res = 0;
    if (h_parent) {
        pthread_mutex_lock(&g_ctab_lock);
        ctab_table_t *t = ctab_from_self(self);
        if (t) {
            int32_t pidx = ctab_resolve_handle(t, h_parent);
            int32_t eidx = ctab_get_or_make_element(t, pidx, elem_idx);
            if (eidx >= 0) res = t->nodes[eidx].handle_va;
        }
        pthread_mutex_unlock(&g_ctab_lock);
    }
    GTA4_RET_STDCALL(c, 3, res);
}

static int ctab_resolve_node_copy(uint32_t self, uint32_t h, uint32_t *out_is_ps, ctab_node_t *out_node) {
    int ok = 0;
    pthread_mutex_lock(&g_ctab_lock);
    ctab_table_t *t = ctab_from_self(self);
    int32_t idx = ctab_resolve_handle(t, h);
    if (t && idx >= 0) {
        *out_is_ps = t->is_ps;
        *out_node  = t->nodes[idx];
        ok = 1;
    }
    pthread_mutex_unlock(&g_ctab_lock);
    return ok;
}

static void ctab_safe_transpose(float *out16, uint32_t mat_va, const ctab_node_t *n, uint32_t out_regs) {
    uint32_t r = (n->rows && n->rows <= 4u) ? n->rows : 4u;
    uint32_t c = (n->cols && n->cols <= 4u) ? n->cols : 4u;
    if (r == 4u && c == 4u && out_regs == 4u) {
        gta4_d3dx9_matrix_transpose(out16, GTA4_PTR(mat_va));
        return;
    }
    uint32_t in_rows = (n->pclass == GTA4_D3DXPC_MATRIX_COLUMNS) ? r : c;
    uint32_t in_cols = (n->pclass == GTA4_D3DXPC_MATRIX_COLUMNS) ? c : r;
    if (in_cols < out_regs) in_cols = out_regs;
    if (in_rows > 4u) in_rows = 4u;
    if (in_cols > 4u) in_cols = 4u;
    uint32_t copy_floats = (in_rows - 1u) * 4u + in_cols;
    if (copy_floats > 16u) copy_floats = 16u;
    float src[16] = {0};
    memcpy(src, GTA4_PTR(mat_va), (size_t)copy_floats * 4u);
    gta4_d3dx9_matrix_transpose(out16, src);
}

static void ctab_upload_matrix(uint32_t is_ps, const ctab_node_t *n,
                               uint32_t mat_va, uint32_t reg_offset, int transpose_call) {
    if (!mat_va) return;
    uint32_t limit = is_ps ? 224u : 256u;
    if (n->reg_index + reg_offset >= limit) return;
    uint32_t regs = (n->pclass == GTA4_D3DXPC_MATRIX_COLUMNS)
                    ? (n->cols ? n->cols : 4u)
                    : (n->rows ? n->rows : 4u);
    if (regs > 4u) regs = 4u;
    if (reg_offset + regs > n->reg_count) {
        regs = (reg_offset < n->reg_count) ? (n->reg_count - reg_offset) : 0u;
    }
    if (n->reg_index + reg_offset + regs > limit) {
        regs = limit - (n->reg_index + reg_offset);
    }
    if (regs == 0) return;

    const float *m = (const float *)GTA4_PTR(mat_va);
    int need_transpose = (n->pclass == GTA4_D3DXPC_MATRIX_COLUMNS) ? (!transpose_call) : (transpose_call != 0);
    if (need_transpose) {
        float tmp[16];
        ctab_safe_transpose(tmp, mat_va, n, regs);
        gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index + reg_offset, tmp, regs);
    } else {
        gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index + reg_offset, m, regs);
    }
}

static void ctab_upload_matrix_array(uint32_t is_ps, const ctab_node_t *n,
                                     uint32_t base_va, uint32_t cnt,
                                     int is_ptr_array, int transpose_call) {
    uint32_t limit = is_ps ? 224u : 256u;
    if (n->reg_index >= limit || n->reg_count == 0 || cnt == 0) return;
    uint32_t max_regs = n->reg_count;
    if (n->reg_index + max_regs > limit) {
        max_regs = limit - n->reg_index;
    }
    if (max_regs > 256u) max_regs = 256u;

    uint32_t stride = (uint32_t)(n->elem_stride_regs > 0 ? n->elem_stride_regs : 4);
    uint32_t regs_per_elem = (n->pclass == GTA4_D3DXPC_MATRIX_COLUMNS)
                             ? (n->cols ? n->cols : 4u)
                             : (n->rows ? n->rows : 4u);
    if (regs_per_elem > 4u) regs_per_elem = 4u;

    int need_transpose = (n->pclass == GTA4_D3DXPC_MATRIX_COLUMNS) ? (!transpose_call) : (transpose_call != 0);

    if (!is_ptr_array && stride == 4u && regs_per_elem == 4u) {
        uint32_t max_elems = (max_regs + 3u) / 4u;
        uint32_t actual_cnt = (cnt < max_elems) ? cnt : max_elems;
        if (actual_cnt == 0) return;
        uint32_t total_regs = actual_cnt * 4u;
        if (total_regs > max_regs) total_regs = max_regs;

        if (!need_transpose) {
            gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index,
                                         (const float *)GTA4_PTR(base_va), total_regs);
            return;
        }

        float batch[256][4];
        uint32_t full_mats = total_regs / 4u;
        if (full_mats > 0) {
            gta4_d3dx9_matrix_transpose_array(batch, GTA4_PTR(base_va), full_mats);
        }
        uint32_t tail_regs = total_regs & 3u;
        if (tail_regs > 0) {
            float tmp[16];
            ctab_safe_transpose(tmp, base_va + full_mats * 64u, n, tail_regs);
            memcpy(batch[full_mats * 4u], tmp, (size_t)tail_regs * 16u);
        }
        gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index, &batch[0][0], total_regs);
        return;
    }

    float batch[256][4];
    uint32_t run_start = 0u;
    uint32_t run_len   = 0u;

    for (uint32_t i = 0; i < cnt; ++i) {
        uint32_t reg_off = i * stride;
        if (reg_off >= max_regs || reg_off >= 256u) break;

        uint32_t m_va = is_ptr_array ? rd32(base_va + i * 4u) : (base_va + i * 64u);
        if (!m_va) {
            if (run_len > 0) {
                gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index + run_start,
                                             &batch[run_start][0], run_len);
                run_len = 0u;
            }
            continue;
        }

        uint32_t elem_regs = regs_per_elem;
        if (reg_off + elem_regs > max_regs) {
            elem_regs = max_regs - reg_off;
        }
        if (reg_off + elem_regs > 256u) {
            elem_regs = 256u - reg_off;
        }
        if (elem_regs == 0) continue;

        if (run_len > 0 && reg_off != run_start + run_len) {
            gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index + run_start,
                                         &batch[run_start][0], run_len);
            run_len = 0u;
        }
        if (run_len == 0) {
            run_start = reg_off;
        }

        const float *m = (const float *)GTA4_PTR(m_va);
        if (need_transpose) {
            if (elem_regs == 4u && (!n->rows || n->rows >= 4u) && (!n->cols || n->cols >= 4u)) {
                gta4_d3dx9_matrix_transpose(batch[reg_off], m);
            } else {
                float tmp[16];
                ctab_safe_transpose(tmp, m_va, n, elem_regs);
                memcpy(batch[reg_off], tmp, (size_t)elem_regs * 16u);
            }
        } else {
            memcpy(batch[reg_off], m, (size_t)elem_regs * 16u);
        }
        run_len += elem_regs;
    }

    if (run_len > 0) {
        gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index + run_start,
                                     &batch[run_start][0], run_len);
    }
}

static void ctab_SetDefaults(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_ctab_lock);
    ctab_table_t *t = ctab_from_self(self);
    if (t) {
        for (uint32_t i = 0; i < t->top_count && i < t->node_count; ++i) {
            const ctab_node_t *n = &t->nodes[i];
            if (!n->default_val_va) continue;
            if (n->reg_set == GTA4_D3DXRS_FLOAT4 && n->reg_count > 0) {
                gta4_d3d9_set_shader_const_f((int)t->is_ps, n->reg_index,
                                             (const float *)GTA4_PTR(n->default_val_va), n->reg_count);
            } else if (n->reg_set == GTA4_D3DXRS_INT4 && n->reg_count > 0) {
                gta4_d3d9_set_shader_const_i((int)t->is_ps, n->reg_index,
                                             (const int32_t *)GTA4_PTR(n->default_val_va), n->reg_count);
            } else if (n->reg_set == GTA4_D3DXRS_BOOL && n->reg_count > 0) {
                gta4_d3d9_set_shader_const_b((int)t->is_ps, n->reg_index,
                                             (const uint32_t *)GTA4_PTR(n->default_val_va), n->reg_count);
            }
        }
    }
    pthread_mutex_unlock(&g_ctab_lock);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void ctab_SetValue(CPU *c) {
    uint32_t data_va = GTA4_ARG(c, 3);
    uint32_t bytes   = GTA4_ARG(c, 4);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (data_va && bytes > 0 && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        const ctab_node_t *n = &node;
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        if (n->reg_set == GTA4_D3DXRS_FLOAT4) {
            uint32_t limit = is_ps ? 224u : 256u;
            if (n->reg_index < limit && n->reg_count > 0u) {
                uint32_t max_regs = limit - n->reg_index;
                if (max_regs > n->reg_count) max_regs = n->reg_count;
                uint32_t regs = (bytes + 15u) / 16u;
                if (regs > max_regs) regs = max_regs;
                if (regs > 0u) {
                    if (bytes >= regs * 16u) {
                        gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index,
                                                     (const float *)GTA4_PTR(data_va), regs);
                    } else {
                        float pad[256][4];
                        memset(pad, 0, (size_t)regs * 16u);
                        memcpy(pad, GTA4_PTR(data_va), bytes);
                        gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index, &pad[0][0], regs);
                    }
                }
            }
        } else if (n->reg_set == GTA4_D3DXRS_INT4) {
            if (n->reg_index < 16u && n->reg_count > 0u) {
                uint32_t max_regs = 16u - n->reg_index;
                if (max_regs > n->reg_count) max_regs = n->reg_count;
                uint32_t regs = (bytes + 15u) / 16u;
                if (regs > max_regs) regs = max_regs;
                if (regs > 0u) {
                    if (bytes >= regs * 16u) {
                        gta4_d3d9_set_shader_const_i((int)is_ps, n->reg_index,
                                                     (const int32_t *)GTA4_PTR(data_va), regs);
                    } else {
                        int32_t pad[16][4];
                        memset(pad, 0, (size_t)regs * 16u);
                        memcpy(pad, GTA4_PTR(data_va), bytes);
                        gta4_d3d9_set_shader_const_i((int)is_ps, n->reg_index, &pad[0][0], regs);
                    }
                }
            }
        } else if (n->reg_set == GTA4_D3DXRS_BOOL) {
            if (n->reg_index < 16u && n->reg_count > 0u) {
                uint32_t max_cnt = 16u - n->reg_index;
                if (max_cnt > n->reg_count) max_cnt = n->reg_count;
                if (bytes >= 4u) {
                    uint32_t cnt = bytes / 4u;
                    if (cnt > max_cnt) cnt = max_cnt;
                    gta4_d3d9_set_shader_const_b((int)is_ps, n->reg_index,
                                                 (const uint32_t *)GTA4_PTR(data_va), cnt);
                } else {
                    uint32_t bval = 0u;
                    memcpy(&bval, GTA4_PTR(data_va), bytes);
                    gta4_d3d9_set_shader_const_b((int)is_ps, n->reg_index, &bval, 1u);
                }
            }
        }
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void ctab_SetBool(CPU *c) {
    uint32_t bval = GTA4_ARG(c, 3) ? 1u : 0u;
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        const ctab_node_t *n = &node;
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        if (n->reg_set == GTA4_D3DXRS_BOOL) {
            gta4_d3d9_set_shader_const_b((int)is_ps, n->reg_index, &bval, 1u);
        } else if (n->reg_set == GTA4_D3DXRS_FLOAT4) {
            float v[4] = { (float)bval, 0.0f, 0.0f, 0.0f };
            gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index, v, 1u);
        }
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

static void ctab_SetBoolArray(CPU *c) {
    uint32_t pb = GTA4_ARG(c, 3), cnt = GTA4_ARG(c, 4);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (pb && cnt > 0 && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        const ctab_node_t *n = &node;
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        if (cnt > n->reg_count) cnt = n->reg_count;
        if (n->reg_set == GTA4_D3DXRS_BOOL) {
            gta4_d3d9_set_shader_const_b((int)is_ps, n->reg_index, (const uint32_t *)GTA4_PTR(pb), cnt);
        }
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void ctab_SetInt(CPU *c) {
    int32_t val = (int32_t)GTA4_ARG(c, 3);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        const ctab_node_t *n = &node;
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        if (n->reg_set == GTA4_D3DXRS_INT4) {
            int32_t iv[4] = { val, 0, 0, 0 };
            gta4_d3d9_set_shader_const_i((int)is_ps, n->reg_index, iv, 1u);
        } else if (n->reg_set == GTA4_D3DXRS_FLOAT4) {
            float fv[4] = { (float)val, 0.0f, 0.0f, 0.0f };
            gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index, fv, 1u);
        }
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

static void ctab_SetIntArray(CPU *c) {
    uint32_t pn = GTA4_ARG(c, 3), cnt = GTA4_ARG(c, 4);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (pn && cnt > 0 && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        const ctab_node_t *n = &node;
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        uint32_t regs = (cnt + 3u) / 4u;
        if (regs > n->reg_count) regs = n->reg_count;
        if (n->reg_set == GTA4_D3DXRS_INT4) {
            gta4_d3d9_set_shader_const_i((int)is_ps, n->reg_index, (const int32_t *)GTA4_PTR(pn), regs);
        }
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void ctab_SetFloat(CPU *c) {
    uint32_t fbits = GTA4_ARG(c, 3);
    float f = 0.0f;
    memcpy(&f, &fbits, 4);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        const ctab_node_t *n = &node;
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        if (n->reg_set == GTA4_D3DXRS_FLOAT4) {
            float fv[4] = { f, 0.0f, 0.0f, 0.0f };
            gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index, fv, 1u);
        }
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

static void ctab_SetFloatArray(CPU *c) {
    uint32_t pf = GTA4_ARG(c, 3), cnt = GTA4_ARG(c, 4);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (pf && cnt > 0 && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        const ctab_node_t *n = &node;
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        if (n->reg_set == GTA4_D3DXRS_FLOAT4) {
            uint32_t limit = is_ps ? 224u : 256u;
            if (n->reg_index < limit) {
                const float *src = (const float *)GTA4_PTR(pf);
                uint32_t regs = (cnt + 3u) / 4u;
                if (regs > n->reg_count) regs = n->reg_count;
                if (n->reg_index + regs > limit) regs = limit - n->reg_index;
                if (regs > 0) {
                    if (cnt >= regs * 4u) {
                        gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index, src, regs);
                    } else {
                        float batch[256][4];
                        batch[regs - 1u][0] = 0.0f;
                        batch[regs - 1u][1] = 0.0f;
                        batch[regs - 1u][2] = 0.0f;
                        batch[regs - 1u][3] = 0.0f;
                        memcpy(&batch[0][0], src, (size_t)cnt * sizeof(float));
                        gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index, &batch[0][0], regs);
                    }
                }
            }
        }
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void ctab_SetVector(CPU *c) {
    uint32_t pv = GTA4_ARG(c, 3);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (pv && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        const ctab_node_t *n = &node;
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        if (n->reg_set == GTA4_D3DXRS_FLOAT4) {
            gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index, (const float *)GTA4_PTR(pv), 1u);
        }
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

static void ctab_SetVectorArray(CPU *c) {
    uint32_t pv = GTA4_ARG(c, 3), cnt = GTA4_ARG(c, 4);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (pv && cnt > 0 && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        const ctab_node_t *n = &node;
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        if (cnt > n->reg_count) cnt = n->reg_count;
        if (n->reg_set == GTA4_D3DXRS_FLOAT4) {
            gta4_d3d9_set_shader_const_f((int)is_ps, n->reg_index, (const float *)GTA4_PTR(pv), cnt);
        }
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void ctab_SetMatrix(CPU *c) {
    uint32_t pm = GTA4_ARG(c, 3);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (pm && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        ctab_upload_matrix(is_ps, &node, pm, 0u, 0);
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

static void ctab_SetMatrixArray(CPU *c) {
    uint32_t pm = GTA4_ARG(c, 3), cnt = GTA4_ARG(c, 4);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (pm && cnt > 0 && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        ctab_upload_matrix_array(is_ps, &node, pm, cnt, 0, 0);
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void ctab_SetMatrixPointerArray(CPU *c) {
    uint32_t ppm = GTA4_ARG(c, 3), cnt = GTA4_ARG(c, 4);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (ppm && cnt > 0 && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        ctab_upload_matrix_array(is_ps, &node, ppm, cnt, 1, 0);
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void ctab_SetMatrixTranspose(CPU *c) {
    uint32_t pm = GTA4_ARG(c, 3);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (pm && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        ctab_upload_matrix(is_ps, &node, pm, 0u, 1);
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

static void ctab_SetMatrixTransposeArray(CPU *c) {
    uint32_t pm = GTA4_ARG(c, 3), cnt = GTA4_ARG(c, 4);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (pm && cnt > 0 && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        ctab_upload_matrix_array(is_ps, &node, pm, cnt, 0, 1);
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void ctab_SetMatrixTransposePointerArray(CPU *c) {
    uint32_t ppm = GTA4_ARG(c, 3), cnt = GTA4_ARG(c, 4);
    uint32_t is_ps = 0;
    ctab_node_t node;
    if (ppm && cnt > 0 && ctab_resolve_node_copy(GTA4_ARG(c, 0), GTA4_ARG(c, 2), &is_ps, &node)) {
        __atomic_fetch_add(&g_ctab_stat_sets, 1u, __ATOMIC_RELAXED);
        ctab_upload_matrix_array(is_ps, &node, ppm, cnt, 1, 1);
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static uint32_t get_ctab_vtbl(void) {
    if (g_vtbl_ctab) return g_vtbl_ctab;
    static const char *const names[27] = {
        "QueryInterface", "AddRef", "Release",
        "GetBufferPointer", "GetBufferSize",
        "GetDesc", "GetConstantDesc", "GetSamplerIndex",
        "GetConstant", "GetConstantByName", "GetConstantElement",
        "SetDefaults", "SetValue",
        "SetBool", "SetBoolArray",
        "SetInt", "SetIntArray",
        "SetFloat", "SetFloatArray",
        "SetVector", "SetVectorArray",
        "SetMatrix", "SetMatrixArray", "SetMatrixPointerArray",
        "SetMatrixTranspose", "SetMatrixTransposeArray", "SetMatrixTransposePointerArray"
    };
    static const gta4_shim_fn fns[27] = {
        ctab_QueryInterface,                /* 0  (3) */
        ctab_AddRef,                        /* 1  (1) */
        ctab_Release,                       /* 2  (1) */
        ctab_GetBufferPointer,              /* 3  (1) */
        ctab_GetBufferSize,                 /* 4  (1) */
        ctab_GetDesc,                       /* 5  (2) */
        ctab_GetConstantDesc,               /* 6  (4) */
        ctab_GetSamplerIndex,               /* 7  (2) */
        ctab_GetConstant,                   /* 8  (3) */
        ctab_GetConstantByName,             /* 9  (3) */
        ctab_GetConstantElement,            /* 10 (3) */
        ctab_SetDefaults,                   /* 11 (2) */
        ctab_SetValue,                      /* 12 (5) */
        ctab_SetBool,                       /* 13 (4) */
        ctab_SetBoolArray,                  /* 14 (5) */
        ctab_SetInt,                        /* 15 (4) */
        ctab_SetIntArray,                   /* 16 (5) */
        ctab_SetFloat,                      /* 17 (4) */
        ctab_SetFloatArray,                 /* 18 (5) */
        ctab_SetVector,                     /* 19 (4) */
        ctab_SetVectorArray,                /* 20 (5) */
        ctab_SetMatrix,                     /* 21 (4) */
        ctab_SetMatrixArray,                /* 22 (5) */
        ctab_SetMatrixPointerArray,         /* 23 (5) */
        ctab_SetMatrixTranspose,            /* 24 (4) */
        ctab_SetMatrixTransposeArray,       /* 25 (5) */
        ctab_SetMatrixTransposePointerArray,/* 26 (5) */
    };
    g_vtbl_ctab = gta4_com_build_vtable("ID3DXConstantTable", names, fns, 27);
    return g_vtbl_ctab;
}

uint32_t gta4_d3d9_ctab_create(uint32_t pFunction_va, uint32_t *out_hr) {
    if (!pFunction_va) {
        if (out_hr) *out_hr = GTA4_E_INVALIDARG;
        return 0;
    }

    uint32_t ver_tok = rd32(pFunction_va);
    uint32_t ver_hi  = ver_tok & 0xFFFF0000u;
    int is_ps = (ver_hi == 0xFFFF0000u) ? 1 : 0;
    if (ver_hi != 0xFFFE0000u && ver_hi != 0xFFFF0000u) {
        if (out_hr) *out_hr = GTA4_E_INVALIDARG;
        return 0;
    }

    uint32_t ctab_va = 0;
    uint32_t ctab_sz = 0;
    uint32_t pos = 1u;
    while (pos < GTA4_CTAB_MAX_SCAN_DWORDS) {
        uint32_t tok = rd32(pFunction_va + pos * 4u);
        if (tok == 0x0000FFFFu) break; /* D3DSIO_END */
        if ((tok & 0x0000FFFFu) == 0x0000FFFEu) { /* D3DSIO_COMMENT */
            uint32_t cdwords = (tok >> 16) & 0x7FFFu;
            if (cdwords >= 8u && rd32(pFunction_va + (pos + 1u) * 4u) == 0x42415443u) {
                ctab_va = pFunction_va + (pos + 2u) * 4u;
                ctab_sz = (cdwords - 1u) * 4u;
                break;
            }
            pos += 1u + cdwords;
        } else {
            pos += 1u;
        }
    }

    pthread_mutex_lock(&g_ctab_lock);
    uint32_t slot = GTA4_CTAB_MAX_TABLES;
    for (uint32_t i = 0; i < GTA4_CTAB_MAX_TABLES; ++i) {
        if (!g_ctab_tables[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == GTA4_CTAB_MAX_TABLES) {
        pthread_mutex_unlock(&g_ctab_lock);
        fprintf(stderr, "[ctab] FATAL: GTA4_CTAB_MAX_TABLES exceeded\n");
        if (out_hr) *out_hr = GTA4_E_FAIL;
        return 0;
    }

    ctab_table_t *t = &g_ctab_tables[slot];
    memset(t, 0, sizeof(*t));
    t->in_use    = 1;
    t->ref_count = 1;
    t->is_ps     = (uint32_t)is_ps;
    t->version   = ver_tok;
    t->handle_cap  = GTA4_CTAB_MAX_NODES;
    t->handle_base = gta4_heap_alloc(t->handle_cap * 4u, 1);

    if (ctab_va && ctab_sz >= 28u) {
        t->ctab_buf_va = gta4_heap_alloc(ctab_sz, 0);
        t->ctab_buf_sz = ctab_sz;
        memcpy(GTA4_PTR(t->ctab_buf_va), GTA4_PTR(ctab_va), ctab_sz);

        const uint8_t *base = (const uint8_t *)GTA4_PTR(t->ctab_buf_va);
        uint32_t hdr_size  = le32(base + 0);
        uint32_t creator_o = le32(base + 4);
        uint32_t version   = le32(base + 8);
        uint32_t num_const = le32(base + 12);
        uint32_t cinfo_off = le32(base + 16);
        uint32_t flags     = le32(base + 20);
        uint32_t target_o  = le32(base + 24);

        if (hdr_size >= 28u && cinfo_off + num_const * 20u <= ctab_sz) {
            t->version    = version;
            t->flags      = flags;
            t->creator_va = (creator_o < ctab_sz) ? (t->ctab_buf_va + creator_o) : 0u;
            t->target_va  = (target_o  < ctab_sz) ? (t->ctab_buf_va + target_o)  : 0u;
            t->top_count  = num_const;

            for (uint32_t i = 0; i < num_const; ++i) {
                int32_t ni = ctab_alloc_node(t);
                if (ni < 0) { t->top_count = i; break; }
                const uint8_t *ci = base + cinfo_off + i * 20u;
                uint32_t name_off = le32(ci + 0);
                uint16_t reg_set  = le16(ci + 4);
                uint16_t reg_idx  = le16(ci + 6);
                uint16_t reg_cnt  = le16(ci + 8);
                uint32_t def_off  = le32(ci + 16);

                t->nodes[ni].reg_set   = reg_set;
                t->nodes[ni].reg_index = reg_idx;
                t->nodes[ni].reg_count = reg_cnt;
                if (name_off < ctab_sz) {
                    t->nodes[ni].name_va = t->ctab_buf_va + name_off;
                    gta4_read_cstr(t->nodes[ni].name_va, t->nodes[ni].name, sizeof(t->nodes[ni].name));
                }
                if (def_off != 0 && def_off < ctab_sz) {
                    t->nodes[ni].default_val_va = t->ctab_buf_va + def_off;
                }
            }

            for (uint32_t i = 0; i < t->top_count; ++i) {
                const uint8_t *ci = base + cinfo_off + i * 20u;
                uint32_t type_off = le32(ci + 12);
                populate_node_from_type(t, (int32_t)i, base, ctab_sz, type_off, 0);
            }
        }
    }

    uint32_t total_tbl = ++g_ctab_stat_tables;
    if (is_ps) g_ctab_stat_ps_tables++; else g_ctab_stat_vs_tables++;
    g_ctab_stat_constants += t->top_count;

    if (total_tbl <= 8 || (total_tbl % 50) == 0) {
        char target[32] = "";
        if (t->target_va) gta4_read_cstr(t->target_va, target, sizeof(target));
        fprintf(stderr, "[ctab] Parsed #%u (%s ver=0x%08X target=\"%s\" constants=%u nodes=%u)\n",
                total_tbl, is_ps ? "PS" : "VS", t->version, target, t->top_count, t->node_count);
    }

    uint32_t obj = 0;
    if (g_ctab_free_va_cnt > 0u) {
        obj = g_ctab_free_vas[--g_ctab_free_va_cnt];
    }
    pthread_mutex_unlock(&g_ctab_lock);

    if (!obj) {
        obj = gta4_com_alloc(16u);
    }
    wr32(obj + 0u, get_ctab_vtbl());
    wr32(obj + 4u, slot);
    if (out_hr) *out_hr = GTA4_S_OK;
    return obj;
}

void gta4_d3d9_ctab_print_stats(void) {
    fprintf(stderr,
            "[ctab] Stats: tables=%u (freed=%u live=%u VS=%u PS=%u) parsed_constants=%u lookups=%u hits=%u set_calls=%u\n",
            g_ctab_stat_tables, g_ctab_stat_freed,
            g_ctab_stat_tables - g_ctab_stat_freed,
            g_ctab_stat_vs_tables, g_ctab_stat_ps_tables,
            g_ctab_stat_constants, g_ctab_stat_lookups, g_ctab_stat_hits, g_ctab_stat_sets);
}

void gta4_d3d9_ctab_shutdown(void) {
    pthread_mutex_lock(&g_ctab_lock);
    for (uint32_t i = 0; i < GTA4_CTAB_MAX_TABLES; ++i) {
        if (g_ctab_tables[i].in_use) {
            if (g_ctab_tables[i].nodes) {
                free(g_ctab_tables[i].nodes);
            }
            if (g_ctab_tables[i].ctab_buf_va) {
                gta4_heap_free(g_ctab_tables[i].ctab_buf_va);
            }
            if (g_ctab_tables[i].handle_base) {
                gta4_heap_free(g_ctab_tables[i].handle_base);
            }
        }
        memset(&g_ctab_tables[i], 0, sizeof(g_ctab_tables[i]));
    }
    memset(g_ctab_free_vas, 0, sizeof(g_ctab_free_vas));
    g_ctab_free_va_cnt = 0;
    g_vtbl_ctab = 0;
    g_ctab_stat_tables    = 0;
    g_ctab_stat_freed     = 0;
    g_ctab_stat_vs_tables = 0;
    g_ctab_stat_ps_tables = 0;
    g_ctab_stat_constants = 0;
    g_ctab_stat_lookups   = 0;
    g_ctab_stat_hits      = 0;
    g_ctab_stat_sets      = 0;
    pthread_mutex_unlock(&g_ctab_lock);
}
