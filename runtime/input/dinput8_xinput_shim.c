/*
 * runtime/input/dinput8_xinput_shim.c
 *
 * Clean-room DINPUT8.dll (DirectInput8Create -> IDirectInput8A/W,
 * IDirectInputDevice8A/W, IDirectInputEffect) and dynamic XInput
 * (xinput9_1_0.dll / xinput1_3.dll / xinput1_4.dll) shims backed by
 * runtime/input/sdl_rp6_input.c.
 */
#include "sdl_rp6_input.h"
#include "../core/dispatch.h"
#include "../core/gta4_symbols.h"
#include "../core/mem.h"

__attribute__((weak)) void gta4_fixes_on_main_thread_input_tick(void *cpu_ctx);

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DI_OK                        0x00000000u
#define DIERR_INVALIDPARAM           0x80070057u
#define DIERR_OUTOFMEMORY            0x8007000Eu
#define DIERR_DEVICENOTREG           0x80040154u
#define DIERR_NOTFOUND               0x80070002u

#define ERROR_SUCCESS                0u
#define ERROR_DEVICE_NOT_CONNECTED   1167u
#define ERROR_EMPTY                  4306u

#define GTA4_MAX_DI_DEVS             32
#define GTA4_MAX_DI_EFFECTS          16
#define GTA4_DI_FREELIST_CAP         64u

typedef struct {
    uint32_t d1;
    uint16_t d2;
    uint16_t d3;
    uint8_t  d4[8];
} di_guid_t;

static void di_read_guid(uint32_t va, di_guid_t *g) {
    g->d1 = rd32(va + 0u);
    g->d2 = rd16(va + 4u);
    g->d3 = rd16(va + 6u);
    memcpy(g->d4, GTA4_PTR(va + 8u), 8u);
}

static void di_write_guid(uint32_t va, const di_guid_t *g) {
    wr32(va + 0u, g->d1);
    wr16(va + 4u, g->d2);
    wr16(va + 6u, g->d3);
    memcpy(GTA4_PTR(va + 8u), g->d4, 8u);
}

static int di_guid_eq(const di_guid_t *a, const di_guid_t *b) {
    return a->d1 == b->d1 && a->d2 == b->d2 && a->d3 == b->d3 &&
           memcmp(a->d4, b->d4, 8u) == 0;
}

static const di_guid_t kGUID_SysMouse = {
    0x6F1D2B60u, 0xD5A0u, 0x11CFu, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}
};
static const di_guid_t kGUID_SysKeyboard = {
    0x6F1D2B61u, 0xD5A0u, 0x11CFu, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}
};
static const di_guid_t kGUID_ConstantForce = {
    0x13541C20u, 0x8E33u, 0x11D0u, {0x9A, 0xD0, 0x00, 0xA0, 0xC9, 0xA0, 0x6E, 0x35}
};
static const di_guid_t kIID_IDirectInput8W = {
    0xBF798031u, 0x483Au, 0x4DA2u, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}
};

typedef enum {
    GTA4_DI_DEV_KEYBOARD = 1,
    GTA4_DI_DEV_MOUSE    = 2,
    GTA4_DI_DEV_GAMEPAD  = 3
} gta4_di_dev_kind_t;

typedef struct {
    int                used;
    uint32_t           guest_obj;
    int                is_unicode;
    gta4_di_dev_kind_t kind;
    int                pad_idx;
    int32_t            axis_min[6];
    int32_t            axis_max[6];
    uint32_t           buffer_size;
    uint32_t           axis_mode;
    uint32_t           seq;
} gta4_di_dev_t;

typedef struct {
    int       used;
    uint32_t  guest_obj;
    int       pad_idx;
    di_guid_t guid;
    uint32_t  duration_us;
    uint32_t  gain;
    int32_t   magnitude;
    int       playing;
} gta4_di_effect_t;

static pthread_mutex_t  g_di_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t         g_vtbl_di8    = 0;
static uint32_t         g_vtbl_didev8 = 0;
static uint32_t         g_vtbl_dieff  = 0;
static uint32_t         g_di_freelist[GTA4_DI_FREELIST_CAP];
static uint32_t         g_di_free_count = 0;
static gta4_di_dev_t    g_di_devs[GTA4_MAX_DI_DEVS];
static gta4_di_effect_t g_di_effects[GTA4_MAX_DI_EFFECTS];
static int              g_xinput_enabled = 1;

static uint32_t alloc_di_com_obj(uint32_t vtbl, uint32_t unicode_flag) {
    pthread_mutex_lock(&g_di_lock);
    uint32_t obj = (g_di_free_count > 0u) ? g_di_freelist[--g_di_free_count] : gta4_com_alloc(16u);
    pthread_mutex_unlock(&g_di_lock);
    if (!obj) return 0u;
    wr32(obj + 0u, vtbl);
    wr32(obj + 4u, 1u);
    wr32(obj + 8u, unicode_flag ? 1u : 0u);
    wr32(obj + 12u, 0u);
    return obj;
}

static gta4_di_dev_t *find_di_dev_locked(uint32_t guest_obj) {
    for (int i = 0; i < GTA4_MAX_DI_DEVS; ++i) {
        if (g_di_devs[i].used && g_di_devs[i].guest_obj == guest_obj) return &g_di_devs[i];
    }
    return NULL;
}

static gta4_di_effect_t *find_di_effect_locked(uint32_t guest_obj) {
    for (int i = 0; i < GTA4_MAX_DI_EFFECTS; ++i) {
        if (g_di_effects[i].used && g_di_effects[i].guest_obj == guest_obj) return &g_di_effects[i];
    }
    return NULL;
}

static di_guid_t make_gamepad_guid(int pad_idx) {
    di_guid_t g = {
        0x47544100u + (uint32_t)(pad_idx & 0xFF),
        0x5041u,
        0x4430u,
        {'G', 'T', 'A', '4', 'P', 'A', 'D', (uint8_t)('0' + (pad_idx & 0x7))}
    };
    return g;
}

static void fill_device_instance(uint32_t dst_va, int is_unicode, gta4_di_dev_kind_t kind, int pad_idx) {
    uint32_t sz = is_unicode ? 1100u : 580u;
    memset(GTA4_PTR(dst_va), 0, sz);
    wr32(dst_va + 0u, sz);

    di_guid_t g;
    uint32_t dev_type = 0u;
    const char *name = "GTA4 Device";
    uint16_t usage = 0x05u;
    if (kind == GTA4_DI_DEV_KEYBOARD) {
        g = kGUID_SysKeyboard;
        dev_type = 0x00000413u;
        name = "Keyboard";
        usage = 0x06u;
    } else if (kind == GTA4_DI_DEV_MOUSE) {
        g = kGUID_SysMouse;
        dev_type = 0x00000212u;
        name = "Mouse";
        usage = 0x02u;
    } else {
        g = make_gamepad_guid(pad_idx);
        dev_type = 0x00010215u;
        name = gta4_sdl_get_gamepad_name(pad_idx);
        usage = 0x05u;
    }

    di_write_guid(dst_va + 4u, &g);
    di_write_guid(dst_va + 20u, &g);
    wr32(dst_va + 36u, dev_type);
    if (is_unicode) {
        gta4_write_wstr_from_utf8(dst_va + 40u, 260u, name);
        gta4_write_wstr_from_utf8(dst_va + 560u, 260u, name);
        wr16(dst_va + 1096u, 0x01u);
        wr16(dst_va + 1098u, usage);
    } else {
        snprintf((char *)GTA4_PTR(dst_va + 40u), 260u, "%s", name);
        snprintf((char *)GTA4_PTR(dst_va + 300u), 260u, "%s", name);
        wr16(dst_va + 576u, 0x01u);
        wr16(dst_va + 578u, usage);
    }
}

/* ---- COM IUnknown ---- */
static void di_qi(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), ppv = GTA4_ARG(c, 2);
    if (!ppv) { GTA4_RET_STDCALL(c, 3, DIERR_INVALIDPARAM); return; }
    if (self >= GTA4_COM_ARENA_BASE && self + 16u <= GTA4_COM_ARENA_END) {
        wr32(self + 4u, rd32(self + 4u) + 1u);
    }
    wr32(ppv, self);
    GTA4_RET_STDCALL(c, 3, DI_OK);
}
static void di_addref(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), rc = 2u;
    if (self >= GTA4_COM_ARENA_BASE && self + 16u <= GTA4_COM_ARENA_END) {
        rc = rd32(self + 4u) + 1u;
        wr32(self + 4u, rc);
    }
    GTA4_RET_STDCALL(c, 1, rc);
}
static void di_release(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), rc = 0u;
    pthread_mutex_lock(&g_di_lock);
    if (self >= GTA4_COM_ARENA_BASE && self + 16u <= GTA4_COM_ARENA_END) {
        uint32_t cur = rd32(self + 4u);
        if (cur > 0u) {
            rc = cur - 1u;
            wr32(self + 4u, rc);
            if (rc == 0u) {
                for (int i = 0; i < GTA4_MAX_DI_DEVS; ++i) {
                    if (g_di_devs[i].used && g_di_devs[i].guest_obj == self) {
                        memset(&g_di_devs[i], 0, sizeof(g_di_devs[i]));
                        break;
                    }
                }
                for (int i = 0; i < GTA4_MAX_DI_EFFECTS; ++i) {
                    if (g_di_effects[i].used && g_di_effects[i].guest_obj == self) {
                        if (g_di_effects[i].playing) {
                            gta4_sdl_set_gamepad_rumble(g_di_effects[i].pad_idx, 0u, 0u, 0u);
                        }
                        memset(&g_di_effects[i], 0, sizeof(g_di_effects[i]));
                        break;
                    }
                }
                if (g_di_free_count < GTA4_DI_FREELIST_CAP) {
                    g_di_freelist[g_di_free_count++] = self;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_di_lock);
    GTA4_RET_STDCALL(c, 1, rc);
}

#define DEF_DI_OK(N) static void di_ok_##N(CPU *c) { GTA4_RET_STDCALL(c, N, DI_OK); }
DEF_DI_OK(1) DEF_DI_OK(2) DEF_DI_OK(3) DEF_DI_OK(4) DEF_DI_OK(5)
#undef DEF_DI_OK

/* ---- IDirectInputEffect ---- */
static void dieff_SetParameters(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), peff = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_di_lock);
    gta4_di_effect_t *ef = find_di_effect_locked(self);
    if (ef && peff) {
        uint32_t sz = rd32(peff + 0u);
        if (sz >= 36u) {
            ef->duration_us = rd32(peff + 8u);
            ef->gain        = rd32(peff + 20u);
            uint32_t cb_sp  = rd32(peff + 40u);
            uint32_t lp_sp  = rd32(peff + 44u);
            if (lp_sp && cb_sp >= 4u) ef->magnitude = (int32_t)rd32(lp_sp);
        }
    }
    pthread_mutex_unlock(&g_di_lock);
    GTA4_RET_STDCALL(c, 3, DI_OK);
}

static void dieff_Start(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_di_lock);
    gta4_di_effect_t *ef = find_di_effect_locked(self);
    int pad_idx = 0;
    uint16_t low = 0u, high = 0u;
    uint32_t dur_ms = 0u;
    int do_rumble = 0;
    if (ef) {
        ef->playing = 1;
        pad_idx = ef->pad_idx;
        int32_t mag = ef->magnitude;
        if (mag < 0) mag = -mag;
        if (mag > 10000) mag = 10000;
        uint32_t gain = ef->gain > 10000u ? 10000u : ef->gain;
        uint32_t scaled = ((uint32_t)mag * gain) / 10000u;
        uint16_t motor = (uint16_t)((scaled * 65535u) / 10000u);
        low = motor;
        high = (uint16_t)(motor / 2u);
        dur_ms = (ef->duration_us == 0xFFFFFFFFu || ef->duration_us == 0u) ? 500u : (ef->duration_us / 1000u);
        if (dur_ms == 0u) dur_ms = 16u;
        do_rumble = 1;
    }
    pthread_mutex_unlock(&g_di_lock);
    if (do_rumble) gta4_sdl_set_gamepad_rumble(pad_idx, low, high, dur_ms);
    GTA4_RET_STDCALL(c, 3, DI_OK);
}

static void dieff_Stop(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_di_lock);
    gta4_di_effect_t *ef = find_di_effect_locked(self);
    int pad_idx = ef ? ef->pad_idx : -1;
    if (ef) ef->playing = 0;
    pthread_mutex_unlock(&g_di_lock);
    if (pad_idx >= 0) gta4_sdl_set_gamepad_rumble(pad_idx, 0u, 0u, 0u);
    GTA4_RET_STDCALL(c, 1, DI_OK);
}

static uint32_t get_dieff_vtbl(void) {
    if (g_vtbl_dieff) return g_vtbl_dieff;
    static const gta4_shim_fn fns[14] = {
        di_qi, di_addref, di_release,
        di_ok_2, /* Initialize */
        di_ok_2, /* GetEffectGuid */
        di_ok_3, /* GetParameters */
        dieff_SetParameters, /* SetParameters */
        dieff_Start, /* Start */
        dieff_Stop,  /* Stop */
        di_ok_2, /* GetEffectStatus */
        di_ok_1, /* Download */
        di_ok_1, /* Unload */
        di_ok_2, /* Escape */
        di_ok_1  /* Reserved */
    };
    g_vtbl_dieff = gta4_com_build_vtable("IDirectInputEffect", NULL, fns, 14);
    return g_vtbl_dieff;
}

/* ---- IDirectInputDevice8A/W ---- */
static int resolve_di_axis_idx(uint32_t dw_how, uint32_t dw_obj) {
    if (dw_how == 0u) return -2;
    if (dw_how == 1u) return (dw_obj <= 20u && (dw_obj & 3u) == 0u) ? (int)(dw_obj / 4u) : -1;
    if (dw_how == 2u) {
        uint32_t inst = (dw_obj >> 8) & 0xFFu;
        return (inst < 6u) ? (int)inst : -1;
    }
    return -1;
}

static void didev_GetCapabilities(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), caps = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_di_lock);
    gta4_di_dev_t *d = find_di_dev_locked(self);
    gta4_di_dev_kind_t kind = d ? d->kind : GTA4_DI_DEV_KEYBOARD;
    int pad_idx = d ? d->pad_idx : 0;
    pthread_mutex_unlock(&g_di_lock);

    if (caps && d) {
        uint32_t sz = rd32(caps + 0u);
        if (sz >= 44u && sz <= 128u) {
            memset(GTA4_PTR(caps + 4u), 0, sz - 4u);
            if (kind == GTA4_DI_DEV_KEYBOARD) {
                wr32(caps + 4u, 0x00000001u);
                wr32(caps + 8u, 0x00000413u);
                wr32(caps + 12u, 0u);
                wr32(caps + 16u, 128u);
                wr32(caps + 20u, 0u);
            } else if (kind == GTA4_DI_DEV_MOUSE) {
                wr32(caps + 4u, 0x00000001u);
                wr32(caps + 8u, 0x00000212u);
                wr32(caps + 12u, 3u);
                wr32(caps + 16u, 5u);
                wr32(caps + 20u, 0u);
            } else {
                uint32_t att = gta4_sdl_is_gamepad_connected(pad_idx) ? 0x00000001u : 0u;
                wr32(caps + 4u, att | 0x00000100u); /* DIDC_FORCEFEEDBACK */
                wr32(caps + 8u, 0x00010215u);
                wr32(caps + 12u, 6u);
                wr32(caps + 16u, 16u);
                wr32(caps + 20u, 1u);
            }
        }
    }
    GTA4_RET_STDCALL(c, 2, DI_OK);
}

static int invoke_cb2(CPU *c, uint32_t cb_va, uint32_t a0, uint32_t a1) {
    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
    push32(c, a1);
    push32(c, a0);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, cb_va);
    uint32_t ret = c->eax;
    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
    return (ret != 0u);
}

static void didev_EnumObjects(CPU *c) {
    uint32_t self   = GTA4_ARG(c, 0);
    uint32_t cb_va  = GTA4_ARG(c, 1);
    uint32_t pv_ref = GTA4_ARG(c, 2);
    uint32_t flags  = GTA4_ARG(c, 3);

    pthread_mutex_lock(&g_di_lock);
    gta4_di_dev_t *d = find_di_dev_locked(self);
    int is_uni = d ? d->is_unicode : 0;
    gta4_di_dev_kind_t kind = d ? d->kind : GTA4_DI_DEV_KEYBOARD;
    pthread_mutex_unlock(&g_di_lock);

    if (d && kind == GTA4_DI_DEV_GAMEPAD && cb_va) {
        uint32_t sz = is_uni ? 576u : 316u;
        uint32_t doi_va = gta4_heap_alloc(sz, 1);
        if (doi_va) {
            int cont = 1;
            static const char *const anames[6] = {
                "X Axis", "Y Axis", "Z Axis", "X Rotation", "Y Rotation", "Z Rotation"
            };
            if (flags == 0u || (flags & 0x03u)) {
                for (uint32_t a = 0; a < 6u && cont; ++a) {
                    memset(GTA4_PTR(doi_va), 0, sz);
                    wr32(doi_va + 0x00u, sz);
                    wr32(doi_va + 0x14u, a * 4u);
                    wr32(doi_va + 0x18u, 0x00000002u | (a << 8));
                    wr32(doi_va + 0x1Cu, (a < 2u) ? 1u : 0u);
                    if (is_uni) gta4_write_wstr_from_utf8(doi_va + 0x20u, 260u, anames[a]);
                    else snprintf((char *)GTA4_PTR(doi_va + 0x20u), 260u, "%s", anames[a]);
                    cont = invoke_cb2(c, cb_va, doi_va, pv_ref);
                }
            }
            if (cont && (flags == 0u || (flags & 0x10u))) {
                memset(GTA4_PTR(doi_va), 0, sz);
                wr32(doi_va + 0x00u, sz);
                wr32(doi_va + 0x14u, 32u);
                wr32(doi_va + 0x18u, 0x00000010u);
                if (is_uni) gta4_write_wstr_from_utf8(doi_va + 0x20u, 260u, "Hat Switch");
                else snprintf((char *)GTA4_PTR(doi_va + 0x20u), 260u, "Hat Switch");
                cont = invoke_cb2(c, cb_va, doi_va, pv_ref);
            }
            if (cont && (flags == 0u || (flags & 0x0Cu))) {
                for (uint32_t b = 0; b < 16u && cont; ++b) {
                    char bname[32];
                    snprintf(bname, sizeof(bname), "Button %u", b + 1u);
                    memset(GTA4_PTR(doi_va), 0, sz);
                    wr32(doi_va + 0x00u, sz);
                    wr32(doi_va + 0x14u, 48u + b);
                    wr32(doi_va + 0x18u, 0x00000008u | (b << 8));
                    if (is_uni) gta4_write_wstr_from_utf8(doi_va + 0x20u, 260u, bname);
                    else snprintf((char *)GTA4_PTR(doi_va + 0x20u), 260u, "%s", bname);
                    cont = invoke_cb2(c, cb_va, doi_va, pv_ref);
                }
            }
            gta4_heap_free(doi_va);
        }
    }
    GTA4_RET_STDCALL(c, 4, DI_OK);
}

static void didev_GetProperty(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), prop = GTA4_ARG(c, 1), pdiph = GTA4_ARG(c, 2);
    pthread_mutex_lock(&g_di_lock);
    gta4_di_dev_t *d = find_di_dev_locked(self);
    if (d && pdiph && prop == 4u && rd32(pdiph) >= 24u) {
        int ax = resolve_di_axis_idx(rd32(pdiph + 12u), rd32(pdiph + 8u));
        if (ax == -2) ax = 0;
        if (ax >= 0 && ax < 6) {
            wr32(pdiph + 16u, (uint32_t)d->axis_min[ax]);
            wr32(pdiph + 20u, (uint32_t)d->axis_max[ax]);
        }
    }
    pthread_mutex_unlock(&g_di_lock);
    GTA4_RET_STDCALL(c, 3, DI_OK);
}

static void didev_SetProperty(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), prop = GTA4_ARG(c, 1), pdiph = GTA4_ARG(c, 2);
    pthread_mutex_lock(&g_di_lock);
    gta4_di_dev_t *d = find_di_dev_locked(self);
    if (d && pdiph) {
        uint32_t diph_sz = rd32(pdiph);
        if (prop == 1u && diph_sz >= 20u) {
            /* DIPROP_BUFFERSIZE (1) */
            d->buffer_size = rd32(pdiph + 16u);
        } else if (prop == 2u && diph_sz >= 20u) {
            /* DIPROP_AXISMODE (2): 0=REL, 1=ABS */
            d->axis_mode = rd32(pdiph + 16u);
        } else if (prop == 4u && diph_sz >= 24u) {
            int32_t lmin = (int32_t)rd32(pdiph + 16u);
            int32_t lmax = (int32_t)rd32(pdiph + 20u);
            if (lmin < lmax) {
                int ax = resolve_di_axis_idx(rd32(pdiph + 12u), rd32(pdiph + 8u));
                if (ax == -2) {
                    for (int a = 0; a < 6; ++a) { d->axis_min[a] = lmin; d->axis_max[a] = lmax; }
                } else if (ax >= 0 && ax < 6) {
                    d->axis_min[ax] = lmin; d->axis_max[ax] = lmax;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_di_lock);
    GTA4_RET_STDCALL(c, 3, DI_OK);
}

static void didev_GetDeviceState(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), cb = GTA4_ARG(c, 1), dst = GTA4_ARG(c, 2);
    gta4_sdl_pump_events();
    if (dst && cb > 0u && cb <= 4096u) {
        pthread_mutex_lock(&g_di_lock);
        gta4_di_dev_t *d = find_di_dev_locked(self);
        gta4_di_dev_t snap;
        int have = 0;
        if (d) { snap = *d; have = 1; }
        pthread_mutex_unlock(&g_di_lock);

        if (have && snap.kind == GTA4_DI_DEV_KEYBOARD && cb == 256u) {
            gta4_sdl_get_keyboard_state((uint8_t *)GTA4_PTR(dst));
        } else if (have && snap.kind == GTA4_DI_DEV_MOUSE) {
            if (gta4_fixes_on_main_thread_input_tick) {
                gta4_fixes_on_main_thread_input_tick(c);
            }
            if (gta4_sdl_is_mouse_enabled() && (cb == 16u || cb == 20u)) {
                uint8_t ms2[20];
                gta4_sdl_get_mouse_state2(ms2);
                memcpy(GTA4_PTR(dst), ms2, cb);
            } else {
                memset(GTA4_PTR(dst), 0, cb);
            }
        } else if (have && snap.kind == GTA4_DI_DEV_GAMEPAD && cb >= 64u) {
            gta4_sdl_get_gamepad_state(snap.pad_idx, snap.axis_min, snap.axis_max,
                                       (uint8_t *)GTA4_PTR(dst), cb);
        } else {
            /* Suppress mouse jitter on handheld / unmapped format (zero out state) */
            memset(GTA4_PTR(dst), 0, cb);
        }
    }
    GTA4_RET_STDCALL(c, 3, DI_OK);
}

static void didev_GetDeviceData(CPU *c) {
    uint32_t self    = GTA4_ARG(c, 0);
    uint32_t cb_obj  = GTA4_ARG(c, 1);
    uint32_t rgdod   = GTA4_ARG(c, 2);
    uint32_t pdw_in  = GTA4_ARG(c, 3);
    uint32_t flags   = GTA4_ARG(c, 4);

    gta4_sdl_pump_events();
    uint32_t req = pdw_in ? rd32(pdw_in) : 0u;
    int peek = (flags & 1u) ? 1 : 0;

    pthread_mutex_lock(&g_di_lock);
    gta4_di_dev_t *d = find_di_dev_locked(self);
    gta4_di_dev_kind_t kind = d ? d->kind : GTA4_DI_DEV_MOUSE;
    int pad_idx = d ? d->pad_idx : 0;
    uint32_t seq_base = d ? d->seq : 0u;
    pthread_mutex_unlock(&g_di_lock);

    if (!d || kind == GTA4_DI_DEV_MOUSE || cb_obj < 16u || !pdw_in) {
        if (pdw_in) wr32(pdw_in, 0u);
        GTA4_RET_STDCALL(c, 5, DI_OK);
        return;
    }

    if (!rgdod && req == 0xFFFFFFFFu) {
        if (!peek) {
            if (kind == GTA4_DI_DEV_KEYBOARD) gta4_sdl_pop_key_events(NULL, 0xFFFFFFFFu, 0);
            else gta4_sdl_pop_pad_events(pad_idx, NULL, 0xFFFFFFFFu, 0);
        }
        wr32(pdw_in, 0u);
        GTA4_RET_STDCALL(c, 5, DI_OK);
        return;
    }

    uint32_t max_out = (req > 64u) ? 64u : req;
    gta4_input_edge_ev_t evs[64];
    uint32_t got = 0u;
    if (rgdod && max_out > 0u) {
        got = (kind == GTA4_DI_DEV_KEYBOARD)
            ? gta4_sdl_pop_key_events(evs, max_out, peek)
            : gta4_sdl_pop_pad_events(pad_idx, evs, max_out, peek);
        for (uint32_t i = 0u; i < got; ++i) {
            uint32_t item = rgdod + i * cb_obj;
            wr32(item + 0u,  evs[i].ofs);
            wr32(item + 4u,  evs[i].data);
            wr32(item + 8u,  evs[i].timestamp_ms);
            wr32(item + 12u, seq_base + i + 1u);
            if (cb_obj >= 20u) wr32(item + 16u, 0u);
        }
        if (!peek && got > 0u) {
            pthread_mutex_lock(&g_di_lock);
            gta4_di_dev_t *dw = find_di_dev_locked(self);
            if (dw) dw->seq += got;
            pthread_mutex_unlock(&g_di_lock);
        }
        if (kind == GTA4_DI_DEV_GAMEPAD && got > 0u) {
            for (uint32_t i = 0u; i < got; ++i) {
                if ((evs[i].ofs >= 0x30u && (evs[i].data & 0x80u) != 0u) ||
                    (evs[i].ofs == 0x20u && evs[i].data != 0xFFFFFFFFu)) {
                    (void)gta4_set_input_mode_kbm(0);
                    if (gta4_va_writable(GTA4_VA_MENU_HOVER_ACTIVE, 1u)) {
                        (void)gta4_safe_wr8(GTA4_VA_MENU_HOVER_ACTIVE, 0u);
                    }
                    break;
                }
            }
        }
    }
    wr32(pdw_in, got);
    GTA4_RET_STDCALL(c, 5, DI_OK);
}

static void didev_GetDeviceInfo(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), dst = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_di_lock);
    gta4_di_dev_t *d = find_di_dev_locked(self);
    if (d && dst) {
        uint32_t sz = rd32(dst);
        fill_device_instance(dst, (sz >= 1080u) ? 1 : 0, d->kind, d->pad_idx);
    }
    pthread_mutex_unlock(&g_di_lock);
    GTA4_RET_STDCALL(c, 2, DI_OK);
}

static void didev_CreateEffect(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), rguid = GTA4_ARG(c, 1), ppeff = GTA4_ARG(c, 3);
    if (!ppeff) { GTA4_RET_STDCALL(c, 5, DIERR_INVALIDPARAM); return; }

    pthread_mutex_lock(&g_di_lock);
    gta4_di_dev_t *d = find_di_dev_locked(self);
    int pad_idx = d ? d->pad_idx : 0;
    int slot = -1;
    for (int i = 0; i < GTA4_MAX_DI_EFFECTS; ++i) {
        if (!g_di_effects[i].used) { slot = i; break; }
    }
    pthread_mutex_unlock(&g_di_lock);

    if (slot < 0) {
        wr32(ppeff, 0u);
        GTA4_RET_STDCALL(c, 5, DIERR_OUTOFMEMORY);
        return;
    }

    uint32_t obj = alloc_di_com_obj(get_dieff_vtbl(), 0u);
    pthread_mutex_lock(&g_di_lock);
    gta4_di_effect_t *ef = &g_di_effects[slot];
    memset(ef, 0, sizeof(*ef));
    ef->used      = 1;
    ef->guest_obj = obj;
    ef->pad_idx   = pad_idx;
    ef->guid      = kGUID_ConstantForce;
    if (rguid) di_read_guid(rguid, &ef->guid);
    ef->gain      = 10000u;
    ef->magnitude = 10000;
    pthread_mutex_unlock(&g_di_lock);

    wr32(ppeff, obj);
    GTA4_RET_STDCALL(c, 5, obj ? DI_OK : DIERR_OUTOFMEMORY);
}

static void didev_EnumEffects(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), cb_va = GTA4_ARG(c, 1), pv_ref = GTA4_ARG(c, 2);
    pthread_mutex_lock(&g_di_lock);
    gta4_di_dev_t *d = find_di_dev_locked(self);
    int is_uni = d ? d->is_unicode : 0;
    int is_pad = (d && d->kind == GTA4_DI_DEV_GAMEPAD);
    pthread_mutex_unlock(&g_di_lock);

    if (is_pad && cb_va) {
        uint32_t sz = is_uni ? 548u : 288u;
        uint32_t ei_va = gta4_heap_alloc(sz, 1);
        if (ei_va) {
            wr32(ei_va + 0u, sz);
            di_write_guid(ei_va + 4u, &kGUID_ConstantForce);
            wr32(ei_va + 20u, 0x01u);
            wr32(ei_va + 24u, 0x00u);
            if (is_uni) gta4_write_wstr_from_utf8(ei_va + 28u, 260u, "Constant Force");
            else snprintf((char *)GTA4_PTR(ei_va + 28u), 260u, "Constant Force");
            invoke_cb2(c, cb_va, ei_va, pv_ref);
            gta4_heap_free(ei_va);
        }
    }
    GTA4_RET_STDCALL(c, 4, DI_OK);
}

static void didev_SetCooperativeLevel(CPU *c) {
    uint32_t self  = GTA4_ARG(c, 0);
    uint32_t hwnd  = GTA4_ARG(c, 1);
    uint32_t flags = GTA4_ARG(c, 2);

    pthread_mutex_lock(&g_di_lock);
    gta4_di_dev_t *d = find_di_dev_locked(self);
    int is_mouse = (d && d->kind == GTA4_DI_DEV_MOUSE) ? 1 : 0;
    pthread_mutex_unlock(&g_di_lock);

    if (is_mouse) {
        gta4_sdl_set_mouse_coop_exclusive(hwnd, (flags & 1u) != 0u);
    }
    GTA4_RET_STDCALL(c, 3, DI_OK);
}

static void didev_Poll(CPU *c) {
    gta4_sdl_pump_events();
    GTA4_RET_STDCALL(c, 1, DI_OK);
}

static uint32_t get_didev8_vtbl(void) {
    if (g_vtbl_didev8) return g_vtbl_didev8;
    static const gta4_shim_fn fns[32] = {
        di_qi, di_addref, di_release,
        didev_GetCapabilities, didev_EnumObjects, didev_GetProperty, didev_SetProperty,
        di_ok_1, di_ok_1,
        didev_GetDeviceState, didev_GetDeviceData,
        di_ok_2, di_ok_2, didev_SetCooperativeLevel, di_ok_4,
        didev_GetDeviceInfo,
        di_ok_3, di_ok_4,
        didev_CreateEffect, didev_EnumEffects,
        di_ok_3, di_ok_2, di_ok_2, di_ok_4, di_ok_2,
        didev_Poll,
        di_ok_4, di_ok_5, di_ok_5, di_ok_4, di_ok_4, di_ok_3
    };
    g_vtbl_didev8 = gta4_com_build_vtable("IDirectInputDevice8", NULL, fns, 32);
    return g_vtbl_didev8;
}

/* ---- IDirectInput8A/W ---- */
static void di8_CreateDevice(CPU *c) {
    uint32_t self     = GTA4_ARG(c, 0);
    uint32_t rguid_va = GTA4_ARG(c, 1);
    uint32_t ppdev    = GTA4_ARG(c, 2);
    if (!ppdev) { GTA4_RET_STDCALL(c, 4, DIERR_INVALIDPARAM); return; }

    int is_uni = (rd32(self + 8u) != 0u) ? 1 : 0;
    uint32_t dev = alloc_di_com_obj(get_didev8_vtbl(), (uint32_t)is_uni);
    if (!dev) { wr32(ppdev, 0u); GTA4_RET_STDCALL(c, 4, DIERR_OUTOFMEMORY); return; }

    gta4_di_dev_kind_t kind = GTA4_DI_DEV_GAMEPAD;
    int pad_idx = 0;
    if (rguid_va) {
        di_guid_t g;
        di_read_guid(rguid_va, &g);
        if (di_guid_eq(&g, &kGUID_SysKeyboard)) kind = GTA4_DI_DEV_KEYBOARD;
        else if (di_guid_eq(&g, &kGUID_SysMouse)) kind = GTA4_DI_DEV_MOUSE;
        else if ((g.d1 & 0xFFFFFF00u) == 0x47544100u) pad_idx = (int)(g.d1 & 0x3u);
    }

    pthread_mutex_lock(&g_di_lock);
    for (int i = 0; i < GTA4_MAX_DI_DEVS; ++i) {
        if (!g_di_devs[i].used) {
            memset(&g_di_devs[i], 0, sizeof(g_di_devs[i]));
            g_di_devs[i].used       = 1;
            g_di_devs[i].guest_obj  = dev;
            g_di_devs[i].is_unicode = is_uni;
            g_di_devs[i].kind       = kind;
            g_di_devs[i].pad_idx    = pad_idx;
            for (int a = 0; a < 6; ++a) {
                g_di_devs[i].axis_min[a] = -255;
                g_di_devs[i].axis_max[a] =  255;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_di_lock);

    wr32(ppdev, dev);
    GTA4_RET_STDCALL(c, 4, DI_OK);
}

static void di8_EnumDevices(CPU *c) {
    uint32_t self     = GTA4_ARG(c, 0);
    uint32_t dev_type = GTA4_ARG(c, 1);
    uint32_t cb_va    = GTA4_ARG(c, 2);
    uint32_t pv_ref   = GTA4_ARG(c, 3);
    int is_uni = (rd32(self + 8u) != 0u) ? 1 : 0;

    if (cb_va) {
        gta4_sdl_pump_events();
        uint32_t sz = is_uni ? 1100u : 580u;
        uint32_t ddi_va = gta4_heap_alloc(sz, 1);
        if (ddi_va) {
            uint32_t primary = dev_type & 0xFFu;
            int cont = 1;
            if (cont && (dev_type == 0u || dev_type == 3u || primary == 0x13u)) {
                fill_device_instance(ddi_va, is_uni, GTA4_DI_DEV_KEYBOARD, 0);
                cont = invoke_cb2(c, cb_va, ddi_va, pv_ref);
            }
            if (cont && (dev_type == 0u || dev_type == 2u || primary == 0x12u)) {
                fill_device_instance(ddi_va, is_uni, GTA4_DI_DEV_MOUSE, 0);
                cont = invoke_cb2(c, cb_va, ddi_va, pv_ref);
            }
            if (cont && (dev_type == 0u || dev_type == 4u || primary == 0x14u || primary == 0x15u)) {
                int npads = gta4_sdl_get_gamepad_count();
                if (npads < 1 && gta4_input_has_injected_gamepad()) npads = 1;
                if (npads > 4) npads = 4;
                for (int p = 0; p < npads && cont; ++p) {
                    fill_device_instance(ddi_va, is_uni, GTA4_DI_DEV_GAMEPAD, p);
                    cont = invoke_cb2(c, cb_va, ddi_va, pv_ref);
                }
            }
            gta4_heap_free(ddi_va);
        }
    }
    GTA4_RET_STDCALL(c, 5, DI_OK);
}

static uint32_t get_di8_vtbl(void) {
    if (g_vtbl_di8) return g_vtbl_di8;
    static const gta4_shim_fn fns[11] = {
        di_qi, di_addref, di_release,
        di8_CreateDevice, di8_EnumDevices,
        di_ok_2, di_ok_3, di_ok_3, di_ok_4, di_ok_5, di_ok_5
    };
    g_vtbl_di8 = gta4_com_build_vtable("IDirectInput8", NULL, fns, 11);
    return g_vtbl_di8;
}

static void shim_DirectInput8Create(CPU *c) {
    uint32_t riid_va = GTA4_ARG(c, 2);
    uint32_t ppv     = GTA4_ARG(c, 3);
    if (!ppv) { GTA4_RET_STDCALL(c, 5, DIERR_INVALIDPARAM); return; }

    int is_uni = 0;
    if (riid_va) {
        di_guid_t g;
        di_read_guid(riid_va, &g);
        if (di_guid_eq(&g, &kIID_IDirectInput8W)) is_uni = 1;
    }
    uint32_t obj = alloc_di_com_obj(get_di8_vtbl(), (uint32_t)is_uni);
    wr32(ppv, obj);
    GTA4_RET_STDCALL(c, 5, obj ? DI_OK : DIERR_OUTOFMEMORY);
}

/* ---- Dynamic XInput (xinput9_1_0.dll / xinput1_3.dll / xinput1_4.dll) ---- */
static void shim_XInputGetState(CPU *c) {
    uint32_t user_idx = GTA4_ARG(c, 0);
    uint32_t pstate   = GTA4_ARG(c, 1);
    if (!pstate) { GTA4_RET_STDCALL(c, 2, 160u); return; }

    gta4_sdl_pump_events();
    if (!g_xinput_enabled) {
        memset(GTA4_PTR(pstate), 0, 16u);
        GTA4_RET_STDCALL(c, 2, ERROR_SUCCESS);
        return;
    }

    gta4_xinput_state_t st;
    if (!gta4_sdl_get_xinput_state((int)user_idx, &st)) {
        memset(GTA4_PTR(pstate), 0, 16u);
        GTA4_RET_STDCALL(c, 2, ERROR_DEVICE_NOT_CONNECTED);
        return;
    }

    wr32(pstate + 0u, st.packet_number);
    wr16(pstate + 4u, st.buttons);
    wr8 (pstate + 6u, st.left_trigger);
    wr8 (pstate + 7u, st.right_trigger);
    wr16(pstate + 8u, (uint16_t)st.thumb_lx);
    wr16(pstate + 10u, (uint16_t)st.thumb_ly);
    wr16(pstate + 12u, (uint16_t)st.thumb_rx);
    wr16(pstate + 14u, (uint16_t)st.thumb_ry);
    GTA4_RET_STDCALL(c, 2, ERROR_SUCCESS);
}

static void shim_XInputSetState(CPU *c) {
    uint32_t user_idx = GTA4_ARG(c, 0);
    uint32_t pvib     = GTA4_ARG(c, 1);
    if (!pvib) { GTA4_RET_STDCALL(c, 2, 160u); return; }
    if (!gta4_sdl_is_gamepad_connected((int)user_idx)) {
        GTA4_RET_STDCALL(c, 2, ERROR_DEVICE_NOT_CONNECTED);
        return;
    }
    uint16_t left_speed  = rd16(pvib + 0u);
    uint16_t right_speed = rd16(pvib + 2u);
    gta4_sdl_set_gamepad_rumble((int)user_idx, left_speed, right_speed, 150u);
    GTA4_RET_STDCALL(c, 2, ERROR_SUCCESS);
}

static void shim_XInputGetCapabilities(CPU *c) {
    uint32_t user_idx = GTA4_ARG(c, 0);
    uint32_t pcaps    = GTA4_ARG(c, 2);
    if (!pcaps) { GTA4_RET_STDCALL(c, 3, 160u); return; }
    if (!gta4_sdl_is_gamepad_connected((int)user_idx)) {
        GTA4_RET_STDCALL(c, 3, ERROR_DEVICE_NOT_CONNECTED);
        return;
    }
    memset(GTA4_PTR(pcaps), 0, 20u);
    wr8 (pcaps + 0u,  0x01u);   /* XINPUT_DEVTYPE_GAMEPAD */
    wr8 (pcaps + 1u,  0x01u);   /* XINPUT_DEVSUBTYPE_GAMEPAD */
    wr16(pcaps + 2u,  0x0000u); /* Flags */
    wr16(pcaps + 4u,  0xF3FFu); /* Gamepad.wButtons */
    wr8 (pcaps + 6u,  0xFFu);   /* bLeftTrigger */
    wr8 (pcaps + 7u,  0xFFu);   /* bRightTrigger */
    wr16(pcaps + 8u,  0x7FFFu); /* sThumbLX */
    wr16(pcaps + 10u, 0x7FFFu); /* sThumbLY */
    wr16(pcaps + 12u, 0x7FFFu); /* sThumbRX */
    wr16(pcaps + 14u, 0x7FFFu); /* sThumbRY */
    wr16(pcaps + 16u, 0xFFFFu); /* Vibration.wLeftMotorSpeed */
    wr16(pcaps + 18u, 0xFFFFu); /* Vibration.wRightMotorSpeed */
    GTA4_RET_STDCALL(c, 3, ERROR_SUCCESS);
}

static void shim_XInputEnable(CPU *c) {
    g_xinput_enabled = (GTA4_ARG(c, 0) != 0u) ? 1 : 0;
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void shim_XInputGetBatteryInformation(CPU *c) {
    uint32_t pbat = GTA4_ARG(c, 2);
    if (pbat) {
        wr8(pbat + 0u, 0x01u); /* BATTERY_TYPE_WIRED */
        wr8(pbat + 1u, 0x03u); /* BATTERY_LEVEL_FULL */
    }
    GTA4_RET_STDCALL(c, 3, ERROR_SUCCESS);
}

static void shim_XInputGetKeystroke(CPU *c) {
    (void)GTA4_ARG(c, 0);
    GTA4_RET_STDCALL(c, 3, ERROR_EMPTY);
}

static void register_xinput_dll(const char *dll_name) {
    gta4_register_import(dll_name, "XInputGetState",              shim_XInputGetState);
    gta4_register_import(dll_name, "Ordinal_100",                 shim_XInputGetState);
    gta4_register_import(dll_name, "XInputSetState",              shim_XInputSetState);
    gta4_register_import(dll_name, "XInputGetCapabilities",       shim_XInputGetCapabilities);
    gta4_register_import(dll_name, "XInputEnable",                shim_XInputEnable);
    gta4_register_import(dll_name, "XInputGetBatteryInformation", shim_XInputGetBatteryInformation);
    gta4_register_import(dll_name, "XInputGetKeystroke",          shim_XInputGetKeystroke);
}

void gta4_register_dinput8_shims(void) {
    gta4_register_import("DINPUT8.dll", "DirectInput8Create", shim_DirectInput8Create);
    register_xinput_dll("xinput9_1_0.dll");
    register_xinput_dll("xinput1_3.dll");
    register_xinput_dll("xinput1_4.dll");
}

void gta4_dinput8_shutdown(void) {
    pthread_mutex_lock(&g_di_lock);
    g_vtbl_di8 = g_vtbl_didev8 = g_vtbl_dieff = 0u;
    g_di_free_count = 0u;
    memset(g_di_devs, 0, sizeof(g_di_devs));
    memset(g_di_effects, 0, sizeof(g_di_effects));
    pthread_mutex_unlock(&g_di_lock);
    gta4_input_shutdown();
}
