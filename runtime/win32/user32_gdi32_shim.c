/*
 * runtime/win32/user32_gdi32_shim.c
 *
 * Clean-room USER32.dll (53 imports) and GDI32.dll (5 imports) HLE shims
 * configured for Retroid Pocket 6 (1920x1080@60Hz) borderless window,
 * event queue, US-ANSI keyboard layout, and clean host window hooks.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "win32_common.h"
#include "../core/dispatch.h"
#include "../core/mem.h"
#include "../core/tls_seh.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define GTA4_MAX_WND_CLASSES 32
#define GTA4_MAX_HWNDS       32
#define GTA4_MSG_QUEUE_CAP   64

typedef struct {
    int      used;
    char     class_name[128];
    uint32_t wndproc;
    uint32_t style;
    uint32_t atom;
} wnd_class_t;

typedef struct {
    int      used;
    uint32_t hwnd;
    uint32_t wndproc;
    uint32_t style;
    uint32_t exstyle;
    uint32_t menu;
    uint32_t parent;
    int32_t  x, y, w, h;
    char     class_name[128];
    char     title[256];
} wnd_obj_t;

typedef struct {
    uint32_t hwnd;
    uint32_t msg;
    uint32_t wparam;
    uint32_t lparam;
} gta4_win_msg_t;

static pthread_mutex_t g_u32_wnd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_msg_lock     = PTHREAD_MUTEX_INITIALIZER;
static wnd_class_t     g_classes[GTA4_MAX_WND_CLASSES];
static wnd_obj_t       g_hwnds[GTA4_MAX_HWNDS];
static uint32_t        g_next_atom        = 0xC001u;
static uint32_t        g_next_hwnd        = 0x00200010u;
static uint32_t        g_next_hook        = 0x00410001u;
static uint32_t        g_next_hdc         = 0x00310002u;
static int32_t         g_cursor_show_cnt  = -1; /* Always hidden on handheld */
static int             g_posted_quit      = 0;
static uint32_t        g_posted_quit_code = 0u;
static uint32_t        g_capture_hwnd     = 0u;
static uint32_t        g_focus_hwnd       = 0u;

static gta4_win_msg_t  g_msg_q[GTA4_MSG_QUEUE_CAP];
static uint32_t        g_msg_head = 0u;
static uint32_t        g_msg_cnt  = 0u;

static pthread_mutex_t     g_hooks_lock = PTHREAD_MUTEX_INITIALIZER;
static gta4_window_hooks_t g_win_hooks  = {0};

void gta4_user32_set_window_hooks(const gta4_window_hooks_t *hooks) {
    pthread_mutex_lock(&g_hooks_lock);
    if (hooks) g_win_hooks = *hooks;
    else memset(&g_win_hooks, 0, sizeof(g_win_hooks));
    pthread_mutex_unlock(&g_hooks_lock);
}

void *gta4_host_get_native_window(uint32_t guest_hwnd) {
    pthread_mutex_lock(&g_hooks_lock);
    void *(*fn)(uint32_t) = g_win_hooks.get_native_window;
    pthread_mutex_unlock(&g_hooks_lock);
    return fn ? fn(guest_hwnd) : NULL;
}

void gta4_host_pump_events(void) {
    pthread_mutex_lock(&g_hooks_lock);
    void (*fn)(void) = g_win_hooks.pump_events;
    pthread_mutex_unlock(&g_hooks_lock);
    if (fn) fn();
}

void gta4_user32_get_display_size(uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = 1920u, h = 1080u;
    pthread_mutex_lock(&g_hooks_lock);
    void (*fn)(uint32_t *, uint32_t *) = g_win_hooks.get_display_size;
    pthread_mutex_unlock(&g_hooks_lock);
    if (fn) {
        fn(&w, &h);
        if (w < 640u) w = 1920u;
        if (h < 480u) h = 1080u;
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

void gta4_user32_enqueue_message(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam) {
    pthread_mutex_lock(&g_msg_lock);
    if (g_msg_cnt < GTA4_MSG_QUEUE_CAP) {
        uint32_t tail = (g_msg_head + g_msg_cnt) % GTA4_MSG_QUEUE_CAP;
        g_msg_q[tail].hwnd   = hwnd;
        g_msg_q[tail].msg    = msg;
        g_msg_q[tail].wparam = wparam;
        g_msg_q[tail].lparam = lparam;
        g_msg_cnt++;
    }
    pthread_mutex_unlock(&g_msg_lock);
}

static wnd_obj_t *find_hwnd_locked(uint32_t hwnd) {
    for (int i = 0; i < GTA4_MAX_HWNDS; ++i) {
        if (g_hwnds[i].used && g_hwnds[i].hwnd == hwnd) return &g_hwnds[i];
    }
    return NULL;
}

static uint32_t invoke_wndproc(CPU *c, uint32_t wndproc, uint32_t hwnd, uint32_t msg,
                               uint32_t wparam, uint32_t lparam) {
    if (!wndproc) return 0u;
    uint32_t saved_ebx = c->ebx;
    uint32_t saved_esi = c->esi;
    uint32_t saved_edi = c->edi;
    uint32_t saved_ebp = c->ebp;
    uint32_t saved_esp = c->esp;
    push32(c, lparam);
    push32(c, wparam);
    push32(c, msg);
    push32(c, hwnd);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, wndproc);
    uint32_t ret = c->eax;
    c->esp = saved_esp;
    c->ebx = saved_ebx;
    c->esi = saved_esi;
    c->edi = saved_edi;
    c->ebp = saved_ebp;
    return ret;
}

/* ============================================================================
 * Window Class & Window Management
 * ============================================================================ */
static void u32_RegisterClassA(CPU *c) {
    uint32_t wc_va = GTA4_ARG(c, 0);
    if (!wc_va) { GTA4_RET_STDCALL(c, 1, 0u); return; }
    uint32_t style    = rd32(wc_va + 0u);
    uint32_t wndproc  = rd32(wc_va + 4u);
    uint32_t cname_va = rd32(wc_va + 36u);
    char cname[128] = "GTA4WindowClass";
    if (cname_va >= 0x10000u) gta4_read_cstr(cname_va, cname, sizeof(cname));

    uint32_t atom = 0u;
    pthread_mutex_lock(&g_u32_wnd_lock);
    for (int i = 0; i < GTA4_MAX_WND_CLASSES; ++i) {
        if (!g_classes[i].used) {
            g_classes[i].used    = 1;
            snprintf(g_classes[i].class_name, sizeof(g_classes[i].class_name), "%s", cname);
            g_classes[i].wndproc = wndproc;
            g_classes[i].style   = style;
            g_classes[i].atom    = g_next_atom++;
            atom = g_classes[i].atom;
            break;
        }
    }
    if (atom == 0u) atom = g_next_atom++;
    pthread_mutex_unlock(&g_u32_wnd_lock);
    GTA4_RET_STDCALL(c, 1, atom);
}

static void u32_UnregisterClassA(CPU *c) {
    char cname[128] = "";
    uint32_t cname_va = GTA4_ARG(c, 0);
    if (cname_va >= 0x10000u) gta4_read_cstr(cname_va, cname, sizeof(cname));
    pthread_mutex_lock(&g_u32_wnd_lock);
    for (int i = 0; i < GTA4_MAX_WND_CLASSES; ++i) {
        if (g_classes[i].used && (cname[0] == '\0' || strcmp(g_classes[i].class_name, cname) == 0)) {
            g_classes[i].used = 0;
        }
    }
    pthread_mutex_unlock(&g_u32_wnd_lock);
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void u32_CreateWindowExA(CPU *c) {
    uint32_t exstyle  = GTA4_ARG(c, 0);
    uint32_t cls_va   = GTA4_ARG(c, 1);
    uint32_t title_va = GTA4_ARG(c, 2);
    uint32_t style    = GTA4_ARG(c, 3);
    int32_t  x        = (int32_t)GTA4_ARG(c, 4);
    int32_t  y        = (int32_t)GTA4_ARG(c, 5);
    int32_t  w        = (int32_t)GTA4_ARG(c, 6);
    int32_t  h        = (int32_t)GTA4_ARG(c, 7);
    uint32_t parent   = GTA4_ARG(c, 8);
    uint32_t menu     = GTA4_ARG(c, 9);

    uint32_t disp_w = 1920u, disp_h = 1080u;
    gta4_user32_get_display_size(&disp_w, &disp_h);
    if (x == (int32_t)0x80000000u) x = 0;
    if (y == (int32_t)0x80000000u) y = 0;
    if (w == (int32_t)0x80000000u || w <= 0) w = (int32_t)disp_w;
    if (h == (int32_t)0x80000000u || h <= 0) h = (int32_t)disp_h;

    char cname[128] = "GTA4WindowClass", title[256] = "Grand Theft Auto IV";
    if (cls_va >= 0x10000u)   gta4_read_cstr(cls_va, cname, sizeof(cname));
    if (title_va >= 0x10000u) gta4_read_cstr(title_va, title, sizeof(title));

    pthread_mutex_lock(&g_u32_wnd_lock);
    uint32_t wndproc = 0u;
    for (int i = 0; i < GTA4_MAX_WND_CLASSES; ++i) {
        if (g_classes[i].used && strcasecmp(g_classes[i].class_name, cname) == 0) {
            wndproc = g_classes[i].wndproc;
            break;
        }
    }
    uint32_t hwnd = g_next_hwnd;
    g_next_hwnd += 0x10u;
    for (int i = 0; i < GTA4_MAX_HWNDS; ++i) {
        if (!g_hwnds[i].used) {
            g_hwnds[i].used    = 1;
            g_hwnds[i].hwnd    = hwnd;
            g_hwnds[i].wndproc = wndproc;
            g_hwnds[i].style   = style;
            g_hwnds[i].exstyle = exstyle;
            g_hwnds[i].menu    = menu;
            g_hwnds[i].parent  = parent;
            g_hwnds[i].x = x; g_hwnds[i].y = y; g_hwnds[i].w = w; g_hwnds[i].h = h;
            snprintf(g_hwnds[i].class_name, sizeof(g_hwnds[i].class_name), "%s", cname);
            snprintf(g_hwnds[i].title, sizeof(g_hwnds[i].title), "%s", title);
            break;
        }
    }
    g_focus_hwnd = hwnd;
    pthread_mutex_unlock(&g_u32_wnd_lock);

    pthread_mutex_lock(&g_hooks_lock);
    void *(*cw_fn)(uint32_t, int, int, const char *) = g_win_hooks.create_window;
    pthread_mutex_unlock(&g_hooks_lock);
    if (cw_fn) (void)cw_fn(hwnd, w, h, title);

    GTA4_RET_STDCALL(c, 12, hwnd);
}

static void u32_DestroyWindow(CPU *c) {
    uint32_t hwnd = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd_locked(hwnd);
    if (w) w->used = 0;
    if (g_capture_hwnd == hwnd) g_capture_hwnd = 0u;
    if (g_focus_hwnd == hwnd) g_focus_hwnd = 0u;
    pthread_mutex_unlock(&g_u32_wnd_lock);

    pthread_mutex_lock(&g_hooks_lock);
    void (*dw_fn)(uint32_t) = g_win_hooks.destroy_window;
    pthread_mutex_unlock(&g_hooks_lock);
    if (dw_fn) dw_fn(hwnd);
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void u32_ShowWindow(CPU *c) {
    uint32_t hwnd = GTA4_ARG(c, 0);
    uint32_t cmd  = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_u32_wnd_lock);
    int exists = (find_hwnd_locked(hwnd) != NULL);
    pthread_mutex_unlock(&g_u32_wnd_lock);
    if (exists && cmd != 0u) {
        gta4_user32_enqueue_message(hwnd, 0x0006u /* WM_ACTIVATE */, 1u /* WA_ACTIVE */, 0u);
    }
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void u32_UpdateWindow(CPU *c) { GTA4_RET_STDCALL(c, 1, 1u); }

static void u32_MoveWindow(CPU *c) {
    uint32_t hwnd = GTA4_ARG(c, 0);
    int32_t  x    = (int32_t)GTA4_ARG(c, 1);
    int32_t  y    = (int32_t)GTA4_ARG(c, 2);
    int32_t  nw   = (int32_t)GTA4_ARG(c, 3);
    int32_t  nh   = (int32_t)GTA4_ARG(c, 4);
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd_locked(hwnd);
    if (w) {
        w->x = x; w->y = y;
        if (nw > 0 && nh > 0) { w->w = nw; w->h = nh; }
    }
    pthread_mutex_unlock(&g_u32_wnd_lock);
    GTA4_RET_STDCALL(c, 6, 1u);
}

static void u32_SetWindowPos(CPU *c) {
    uint32_t hwnd  = GTA4_ARG(c, 0);
    uint32_t flags = GTA4_ARG(c, 6);
    int do_resize = 0;
    int32_t rw = 0, rh = 0;
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd_locked(hwnd);
    if (w) {
        if (!(flags & 0x0002u)) { w->x = (int32_t)GTA4_ARG(c, 2); w->y = (int32_t)GTA4_ARG(c, 3); }
        if (!(flags & 0x0001u)) {
            int32_t nw = (int32_t)GTA4_ARG(c, 4);
            int32_t nh = (int32_t)GTA4_ARG(c, 5);
            if (nw > 0 && nh > 0) { w->w = nw; w->h = nh; do_resize = 1; rw = nw; rh = nh; }
        }
    }
    pthread_mutex_unlock(&g_u32_wnd_lock);
    if (do_resize) {
        pthread_mutex_lock(&g_hooks_lock);
        void (*rs_fn)(uint32_t, int, int) = g_win_hooks.resize_window;
        pthread_mutex_unlock(&g_hooks_lock);
        if (rs_fn) rs_fn(hwnd, rw, rh);
    }
    GTA4_RET_STDCALL(c, 7, 1u);
}

static void u32_SetWindowLongA(CPU *c) {
    uint32_t hwnd = GTA4_ARG(c, 0);
    int32_t  idx  = (int32_t)GTA4_ARG(c, 1);
    uint32_t val  = GTA4_ARG(c, 2);
    uint32_t prev = 0u;
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd_locked(hwnd);
    if (w) {
        if (idx == -16) { prev = w->style; w->style = val; }
        else if (idx == -20) { prev = w->exstyle; w->exstyle = val; }
        else if (idx == -4) { prev = w->wndproc; w->wndproc = val; }
    }
    pthread_mutex_unlock(&g_u32_wnd_lock);
    GTA4_RET_STDCALL(c, 3, prev);
}

static void u32_SetWindowTextA(CPU *c) {
    uint32_t hwnd = GTA4_ARG(c, 0);
    char txt[256] = "";
    gta4_read_cstr(GTA4_ARG(c, 1), txt, sizeof(txt));
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd_locked(hwnd);
    if (w) snprintf(w->title, sizeof(w->title), "%s", txt);
    pthread_mutex_unlock(&g_u32_wnd_lock);
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void u32_IsWindow(CPU *c) {
    uint32_t hwnd = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_u32_wnd_lock);
    int ok = (find_hwnd_locked(hwnd) != NULL);
    pthread_mutex_unlock(&g_u32_wnd_lock);
    GTA4_RET_STDCALL(c, 1, (uint32_t)ok);
}

static void u32_IsWindowUnicode(CPU *c) { GTA4_RET_STDCALL(c, 1, 0u); }
static void u32_IsIconic(CPU *c)        { GTA4_RET_STDCALL(c, 1, 0u); }
static void u32_GetDesktopWindow(CPU *c){ GTA4_RET_STDCALL(c, 0, 0x00200000u); }

static void u32_GetParent(CPU *c) {
    uint32_t hwnd = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd_locked(hwnd);
    uint32_t p = w ? w->parent : 0u;
    pthread_mutex_unlock(&g_u32_wnd_lock);
    GTA4_RET_STDCALL(c, 1, p);
}

static void u32_GetClientRect(CPU *c) {
    uint32_t hwnd = GTA4_ARG(c, 0);
    uint32_t rc   = GTA4_ARG(c, 1);
    uint32_t dw = 1920u, dh = 1080u;
    gta4_user32_get_display_size(&dw, &dh);
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd_locked(hwnd);
    int32_t cw = (w && w->w > 0) ? w->w : (int32_t)dw;
    int32_t ch = (w && w->h > 0) ? w->h : (int32_t)dh;
    pthread_mutex_unlock(&g_u32_wnd_lock);
    if (rc) {
        wr32(rc + 0u,  0u);
        wr32(rc + 4u,  0u);
        wr32(rc + 8u,  (uint32_t)cw);
        wr32(rc + 12u, (uint32_t)ch);
    }
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void u32_GetWindowInfo(CPU *c) {
    uint32_t hwnd   = GTA4_ARG(c, 0);
    uint32_t pwi_va = GTA4_ARG(c, 1);
    if (!pwi_va) { GTA4_RET_STDCALL(c, 2, 0u); return; }
    uint32_t dw = 1920u, dh = 1080u;
    gta4_user32_get_display_size(&dw, &dh);
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd_locked(hwnd);
    int32_t cw = (w && w->w > 0) ? w->w : (int32_t)dw;
    int32_t ch = (w && w->h > 0) ? w->h : (int32_t)dh;
    uint32_t style = w ? w->style : 0x90000000u;
    uint32_t exs   = w ? w->exstyle : 0u;
    pthread_mutex_unlock(&g_u32_wnd_lock);

    memset(GTA4_PTR(pwi_va), 0, 60);
    wr32(pwi_va + 0u,  60u);
    wr32(pwi_va + 12u, (uint32_t)cw);
    wr32(pwi_va + 16u, (uint32_t)ch);
    wr32(pwi_va + 28u, (uint32_t)cw);
    wr32(pwi_va + 32u, (uint32_t)ch);
    wr32(pwi_va + 36u, style);
    wr32(pwi_va + 40u, exs);
    wr32(pwi_va + 44u, 1u); /* WS_ACTIVECAPTION */
    wr16(pwi_va + 56u, 0xC001u);
    wr16(pwi_va + 58u, 0x0501u);
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void u32_AdjustWindowRect(CPU *c) { GTA4_RET_STDCALL(c, 3, 1u); }

static void u32_SetRect(CPU *c) {
    uint32_t rc = GTA4_ARG(c, 0);
    if (rc) {
        wr32(rc + 0u,  GTA4_ARG(c, 1));
        wr32(rc + 4u,  GTA4_ARG(c, 2));
        wr32(rc + 8u,  GTA4_ARG(c, 3));
        wr32(rc + 12u, GTA4_ARG(c, 4));
    }
    GTA4_RET_STDCALL(c, 5, 1u);
}

static void u32_SetFocus(CPU *c) {
    uint32_t prev = g_focus_hwnd;
    g_focus_hwnd = GTA4_ARG(c, 0);
    GTA4_RET_STDCALL(c, 1, prev);
}

static void u32_SetCapture(CPU *c) {
    uint32_t prev = g_capture_hwnd;
    g_capture_hwnd = GTA4_ARG(c, 0);
    GTA4_RET_STDCALL(c, 1, prev);
}

static void u32_ReleaseCapture(CPU *c) {
    g_capture_hwnd = 0u;
    GTA4_RET_STDCALL(c, 0, 1u);
}

static void u32_LoadCursorA(CPU *c) { GTA4_RET_STDCALL(c, 2, 0x00010001u); }
static void u32_LoadIconA(CPU *c)   { GTA4_RET_STDCALL(c, 2, 0x00010002u); }
static void u32_ShowCursor(CPU *c) {
    int bshow = (GTA4_ARG(c, 0) != 0u);
    if (bshow) {
        if (g_cursor_show_cnt < -1) g_cursor_show_cnt++;
    } else {
        g_cursor_show_cnt--;
    }
    GTA4_RET_STDCALL(c, 1, (uint32_t)g_cursor_show_cnt);
}

static void u32_GetDC(CPU *c) {
    (void)GTA4_ARG(c, 0);
    GTA4_RET_STDCALL(c, 1, 0x00310001u);
}
static void u32_ReleaseDC(CPU *c) { GTA4_RET_STDCALL(c, 2, 1u); }

static void u32_GetSystemMetrics(CPU *c) {
    int32_t idx = (int32_t)GTA4_ARG(c, 0);
    uint32_t scr_w = 1920u, scr_h = 1080u;
    gta4_user32_get_display_size(&scr_w, &scr_h);
    uint32_t val = 0u;
    switch (idx) {
        case 0:  val = scr_w; break; /* SM_CXSCREEN */
        case 1:  val = scr_h; break; /* SM_CYSCREEN */
        case 16: val = scr_w; break; /* SM_CXFULLSCREEN */
        case 17: val = scr_h; break; /* SM_CYFULLSCREEN */
        case 78: val = scr_w; break; /* SM_CXVIRTUALSCREEN */
        case 79: val = scr_h; break; /* SM_CYVIRTUALSCREEN */
        case 80: val = 1u;    break; /* SM_CMONITORS */
        default: val = 0u;    break;
    }
    GTA4_RET_STDCALL(c, 1, val);
}

static void u32_EnumDisplayDevicesA(CPU *c) {
    uint32_t dev_num = GTA4_ARG(c, 1);
    uint32_t dd_va   = GTA4_ARG(c, 2);
    if (dev_num != 0u || !dd_va) { GTA4_RET_STDCALL(c, 4, 0u); return; }
    uint32_t cb = rd32(dd_va);
    if (cb < 424u) cb = 424u;
    memset(GTA4_PTR(dd_va), 0, cb);
    wr32(dd_va + 0u, cb);
    snprintf((char *)GTA4_PTR(dd_va + 4u),   32,  "\\\\.\\DISPLAY1");
    snprintf((char *)GTA4_PTR(dd_va + 36u),  128, "RP6 Adreno 740 Turnip");
    wr32(dd_va + 164u, 0x00000005u); /* DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_PRIMARY_DEVICE */
    snprintf((char *)GTA4_PTR(dd_va + 168u), 128, "PCI\\VEN_5143&DEV_0740");
    GTA4_RET_STDCALL(c, 4, 1u);
}

static void u32_SystemParametersInfoA(CPU *c) {
    uint32_t action = GTA4_ARG(c, 0);
    uint32_t pv     = GTA4_ARG(c, 2);
    uint32_t dw = 1920u, dh = 1080u;
    gta4_user32_get_display_size(&dw, &dh);
    if (pv) {
        if (action == 0x0030u) { /* SPI_GETWORKAREA */
            wr32(pv + 0u, 0u); wr32(pv + 4u, 0u); wr32(pv + 8u, dw); wr32(pv + 12u, dh);
        } else if (action == 0x0010u) { /* SPI_GETSCREENSAVEACTIVE */
            wr32(pv, 0u);
        } else if (action == 0x003Au || action == 0x0034u || action == 0x0032u) {
            /* STICKYKEYS / TOGGLEKEYS / FILTERKEYS */
            wr32(pv + 4u, 0u);
        }
    }
    GTA4_RET_STDCALL(c, 4, 1u);
}

/* ============================================================================
 * Message Pump & Window Procedures
 * ============================================================================ */
static void u32_PeekMessageA(CPU *c) {
    uint32_t msg_va  = GTA4_ARG(c, 0);
    uint32_t hwnd    = GTA4_ARG(c, 1);
    uint32_t msg_min = GTA4_ARG(c, 2);
    uint32_t msg_max = GTA4_ARG(c, 3);
    uint32_t remove  = GTA4_ARG(c, 4) & 1u;

    static uint64_t s_last_pump_ms = 0u;
    uint64_t now_ms = gta4_monotonic_ms();
    if (now_ms - s_last_pump_ms >= 8ull) {
        s_last_pump_ms = now_ms;
        gta4_host_pump_events();
    }

    if (gta4_win32_is_app_paused() && !gta4_win32_is_shutting_down()) {
        struct timespec pause_ts = { 0, 16000000L };
        nanosleep(&pause_ts, NULL);
        GTA4_RET_STDCALL(c, 5, 0u);
        return;
    }

    pthread_mutex_lock(&g_msg_lock);
    int found = -1;
    for (uint32_t i = 0u; i < g_msg_cnt; ++i) {
        uint32_t idx = (g_msg_head + i) % GTA4_MSG_QUEUE_CAP;
        const gta4_win_msg_t *cand = &g_msg_q[idx];
        int hwnd_ok  = (hwnd == 0u || cand->hwnd == hwnd);
        int range_ok = ((msg_min == 0u && msg_max == 0u) || (cand->msg >= msg_min && cand->msg <= msg_max));
        if (hwnd_ok && range_ok) { found = (int)i; break; }
    }
    if (found >= 0) {
        uint32_t fidx = (g_msg_head + (uint32_t)found) % GTA4_MSG_QUEUE_CAP;
        gta4_win_msg_t m = g_msg_q[fidx];
        if (remove) {
            for (uint32_t i = (uint32_t)found; i + 1u < g_msg_cnt; ++i) {
                uint32_t dst = (g_msg_head + i) % GTA4_MSG_QUEUE_CAP;
                uint32_t src = (g_msg_head + i + 1u) % GTA4_MSG_QUEUE_CAP;
                g_msg_q[dst] = g_msg_q[src];
            }
            g_msg_cnt--;
            if (g_msg_cnt == 0u) g_msg_head = 0u;
        }
        pthread_mutex_unlock(&g_msg_lock);
        if (msg_va) {
            wr32(msg_va + 0u,  m.hwnd);
            wr32(msg_va + 4u,  m.msg);
            wr32(msg_va + 8u,  m.wparam);
            wr32(msg_va + 12u, m.lparam);
            wr32(msg_va + 16u, (uint32_t)gta4_monotonic_ms());
            wr32(msg_va + 20u, 0u);
            wr32(msg_va + 24u, 0u);
        }
        GTA4_RET_STDCALL(c, 5, 1u);
        return;
    }
    pthread_mutex_unlock(&g_msg_lock);

    int quit_range_ok = ((msg_min == 0u && msg_max == 0u) || (0x0012u >= msg_min && 0x0012u <= msg_max));
    if (quit_range_ok) {
        int has_quit = 0;
        uint32_t qcode = 0u;
        pthread_mutex_lock(&g_hooks_lock);
        int (*cq_fn)(int) = g_win_hooks.consume_quit;
        pthread_mutex_unlock(&g_hooks_lock);
        if (cq_fn && cq_fn((int)remove)) has_quit = 1;
        if (!has_quit) {
            pthread_mutex_lock(&g_msg_lock);
            if (g_posted_quit) {
                has_quit = 1;
                qcode = g_posted_quit_code;
                if (remove) g_posted_quit = 0;
            }
            pthread_mutex_unlock(&g_msg_lock);
        }
        if (has_quit) {
            if (msg_va) {
                wr32(msg_va + 0u,  hwnd);
                wr32(msg_va + 4u,  0x0012u); /* WM_QUIT */
                wr32(msg_va + 8u,  qcode);
                wr32(msg_va + 12u, 0u);
                wr32(msg_va + 16u, (uint32_t)gta4_monotonic_ms());
                wr32(msg_va + 20u, 0u);
                wr32(msg_va + 24u, 0u);
            }
            GTA4_RET_STDCALL(c, 5, 1u);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 5, 0u);
}

static void u32_TranslateMessage(CPU *c) { GTA4_RET_STDCALL(c, 1, 0u); }

static void u32_DispatchMessageA(CPU *c) {
    uint32_t msg_va = GTA4_ARG(c, 0);
    uint32_t ret = 0u;
    if (msg_va) {
        uint32_t hwnd = rd32(msg_va + 0u);
        uint32_t msg  = rd32(msg_va + 4u);
        uint32_t wp   = rd32(msg_va + 8u);
        uint32_t lp   = rd32(msg_va + 12u);
        pthread_mutex_lock(&g_u32_wnd_lock);
        wnd_obj_t *w = find_hwnd_locked(hwnd);
        uint32_t wndproc = w ? w->wndproc : 0u;
        pthread_mutex_unlock(&g_u32_wnd_lock);
        if (wndproc) ret = invoke_wndproc(c, wndproc, hwnd, msg, wp, lp);
    }
    GTA4_RET_STDCALL(c, 1, ret);
}

static void u32_SendMessageA(CPU *c) {
    uint32_t hwnd = GTA4_ARG(c, 0);
    uint32_t msg  = GTA4_ARG(c, 1);
    uint32_t wp   = GTA4_ARG(c, 2);
    uint32_t lp   = GTA4_ARG(c, 3);
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd_locked(hwnd);
    uint32_t wndproc = w ? w->wndproc : 0u;
    pthread_mutex_unlock(&g_u32_wnd_lock);
    uint32_t ret = wndproc ? invoke_wndproc(c, wndproc, hwnd, msg, wp, lp) : 0u;
    GTA4_RET_STDCALL(c, 4, ret);
}

static void u32_DefWindowProcA(CPU *c) { GTA4_RET_STDCALL(c, 4, 0u); }
static void u32_DefWindowProcW(CPU *c) { GTA4_RET_STDCALL(c, 4, 0u); }

/* ============================================================================
 * Text Formatting, MessageBox, US-ANSI Keyboard Layout & Hooks
 * ============================================================================ */
static void u32_wsprintfA(CPU *c) {
    uint32_t out_va = GTA4_ARG(c, 0);
    uint32_t fmt_va = GTA4_ARG(c, 1);
    if (!out_va || !fmt_va) { GTA4_RET_CDECL(c, 0u); return; }

    char fmt[512];
    gta4_read_cstr(fmt_va, fmt, sizeof(fmt));

    char out[2048];
    size_t oi = 0u;
    uint32_t arg_idx = 2u;

    for (size_t i = 0u; fmt[i] && oi + 1u < sizeof(out); ++i) {
        if (fmt[i] != '%') {
            out[oi++] = fmt[i];
            continue;
        }
        i++;
        if (fmt[i] == '%') { out[oi++] = '%'; continue; }
        if (fmt[i] == '\0') break;

        char spec[32];
        size_t si = 0u;
        spec[si++] = '%';
        while (fmt[i] && (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' ||
                          fmt[i] == '0' || fmt[i] == '#')) {
            if (si + 2u < sizeof(spec)) spec[si++] = fmt[i];
            i++;
        }
        while (fmt[i] && isdigit((unsigned char)fmt[i])) {
            if (si + 2u < sizeof(spec)) spec[si++] = fmt[i];
            i++;
        }
        if (fmt[i] == '.') {
            if (si + 2u < sizeof(spec)) spec[si++] = '.';
            i++;
            while (fmt[i] && isdigit((unsigned char)fmt[i])) {
                if (si + 2u < sizeof(spec)) spec[si++] = fmt[i];
                i++;
            }
        }
        int is_long = 0, is_short = 0, is_i64 = 0;
        if (fmt[i] == 'l') { is_long = 1; i++; }
        else if (fmt[i] == 'h') { is_short = 1; i++; }
        else if (fmt[i] == 'I' && fmt[i + 1] == '6' && fmt[i + 2] == '4') { is_i64 = 1; i += 3; }

        char conv = fmt[i];
        if (!conv) break;

        if (conv == 's') {
            uint32_t sva = GTA4_ARG(c, arg_idx++);
            char sbuf[512] = "(null)";
            if (sva >= 0x10000u) gta4_read_cstr(sva, sbuf, sizeof(sbuf));
            spec[si++] = 's'; spec[si] = '\0';
            int n = snprintf(out + oi, sizeof(out) - oi, spec, sbuf);
            if (n > 0) oi += (size_t)n;
        } else if (conv == 'S') {
            uint32_t sva = GTA4_ARG(c, arg_idx++);
            char sbuf[512] = "(null)";
            if (sva >= 0x10000u) gta4_read_wstr_utf8(sva, sbuf, sizeof(sbuf));
            spec[si++] = 's'; spec[si] = '\0';
            int n = snprintf(out + oi, sizeof(out) - oi, spec, sbuf);
            if (n > 0) oi += (size_t)n;
        } else if (conv == 'c') {
            uint32_t v = GTA4_ARG(c, arg_idx++);
            spec[si++] = 'c'; spec[si] = '\0';
            int n = snprintf(out + oi, sizeof(out) - oi, spec, (int)(v & 0xFFu));
            if (n > 0) oi += (size_t)n;
        } else if (conv == 'p') {
            uint32_t v = GTA4_ARG(c, arg_idx++);
            int n = snprintf(out + oi, sizeof(out) - oi, "%08X", v);
            if (n > 0) oi += (size_t)n;
        } else if (conv == 'd' || conv == 'i') {
            if (is_i64) {
                int64_t v = (int64_t)GTA4_ARG64(c, arg_idx);
                arg_idx += 2u;
                spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = '\0';
                int n = snprintf(out + oi, sizeof(out) - oi, spec, (long long)v);
                if (n > 0) oi += (size_t)n;
            } else {
                int32_t v = is_short ? (int16_t)GTA4_ARG(c, arg_idx++) : (int32_t)GTA4_ARG(c, arg_idx++);
                spec[si++] = conv; spec[si] = '\0';
                int n = snprintf(out + oi, sizeof(out) - oi, spec, (int)v);
                if (n > 0) oi += (size_t)n;
            }
        } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            if (is_i64) {
                uint64_t v = GTA4_ARG64(c, arg_idx);
                arg_idx += 2u;
                spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = '\0';
                int n = snprintf(out + oi, sizeof(out) - oi, spec, (unsigned long long)v);
                if (n > 0) oi += (size_t)n;
            } else {
                uint32_t v = is_short ? (uint16_t)GTA4_ARG(c, arg_idx++) : GTA4_ARG(c, arg_idx++);
                (void)is_long;
                spec[si++] = conv; spec[si] = '\0';
                int n = snprintf(out + oi, sizeof(out) - oi, spec, (unsigned)v);
                if (n > 0) oi += (size_t)n;
            }
        } else {
            out[oi++] = conv;
        }
        if (oi >= sizeof(out)) { oi = sizeof(out) - 1u; break; }
    }
    out[oi] = '\0';
    memcpy(GTA4_PTR(out_va), out, oi + 1u);
    GTA4_RET_CDECL(c, (uint32_t)oi); /* wsprintfA is __cdecl! */
}

static void u32_CharLowerBuffA(CPU *c) {
    uint32_t va  = GTA4_ARG(c, 0);
    uint32_t len = GTA4_ARG(c, 1);
    if (va && len > 0u) {
        for (uint32_t i = 0u; i < len; ++i) {
            uint8_t ch = rd8(va + i);
            if (ch >= 'A' && ch <= 'Z') wr8(va + i, (uint8_t)(ch + ('a' - 'A')));
        }
    }
    GTA4_RET_STDCALL(c, 2, len);
}

static void u32_MessageBoxA(CPU *c) {
    char text[512], cap[256];
    gta4_read_cstr(GTA4_ARG(c, 1), text, sizeof(text));
    gta4_read_cstr(GTA4_ARG(c, 2), cap, sizeof(cap));
    uint32_t mb_type = GTA4_ARG(c, 3) & 0x0Fu;
    uint32_t ret = (mb_type == 4u || mb_type == 3u) ? 6u : 1u;
    fprintf(stderr, "[MessageBoxA] [%s] %s -> %u\n", cap, text, ret);
    fflush(stderr);
    if (strstr(cap, "FATAL") || strstr(cap, "ERROR") || strstr(text, "fault")) {
        gta4_dispatch_dump_crash_info(2, c);
    }
    GTA4_RET_STDCALL(c, 4, ret);
}

static void u32_MessageBoxW(CPU *c) {
    char text[512], cap[256];
    gta4_read_wstr_utf8(GTA4_ARG(c, 1), text, sizeof(text));
    gta4_read_wstr_utf8(GTA4_ARG(c, 2), cap, sizeof(cap));
    uint32_t mb_type = GTA4_ARG(c, 3) & 0x0Fu;
    uint32_t ret = (mb_type == 4u || mb_type == 3u) ? 6u : 1u;
    fprintf(stderr, "[MessageBoxW] [%s] %s -> %u\n", cap, text, ret);
    fflush(stderr);
    if (strstr(cap, "FATAL") || strstr(cap, "ERROR") || strstr(text, "fault")) {
        gta4_dispatch_dump_crash_info(2, c);
    }
    GTA4_RET_STDCALL(c, 4, ret);
}

static void u32_LoadKeyboardLayoutA(CPU *c) { GTA4_RET_STDCALL(c, 2, 0x04090409u); }
static void u32_GetKeyboardLayout(CPU *c)   { GTA4_RET_STDCALL(c, 1, 0x04090409u); }

static void u32_GetKeyboardLayoutNameA(CPU *c) {
    uint32_t buf_va = GTA4_ARG(c, 0);
    if (buf_va) snprintf((char *)GTA4_PTR(buf_va), 16, "00000409");
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void u32_GetKeyboardState(CPU *c) {
    uint32_t st_va = GTA4_ARG(c, 0);
    if (st_va) memset(GTA4_PTR(st_va), 0, 256);
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void u32_GetKeyboardType(CPU *c) {
    uint32_t flag = GTA4_ARG(c, 0);
    uint32_t ret = (flag == 0u) ? 4u : ((flag == 2u) ? 12u : 0u);
    GTA4_RET_STDCALL(c, 1, ret);
}

static uint8_t us_ansi_vk_to_char(uint32_t vk, int shifted) {
    if (vk >= 'A' && vk <= 'Z') return (uint8_t)(shifted ? vk : (vk + 32u));
    if (vk >= '0' && vk <= '9') {
        static const char kShiftNum[10] = { ')','!','@','#','$','%','^','&','*','(' };
        return (uint8_t)(shifted ? kShiftNum[vk - '0'] : (char)vk);
    }
    switch (vk) {
        case 0x08u: return '\b';
        case 0x09u: return '\t';
        case 0x0Du: return '\r';
        case 0x1Bu: return 0x1Bu;
        case 0x20u: return ' ';
        case 0xBAu: return (uint8_t)(shifted ? ':' : ';');
        case 0xBBu: return (uint8_t)(shifted ? '+' : '=');
        case 0xBCu: return (uint8_t)(shifted ? '<' : ',');
        case 0xBDu: return (uint8_t)(shifted ? '_' : '-');
        case 0xBEu: return (uint8_t)(shifted ? '>' : '.');
        case 0xBFu: return (uint8_t)(shifted ? '?' : '/');
        case 0xC0u: return (uint8_t)(shifted ? '~' : '`');
        case 0xDBu: return (uint8_t)(shifted ? '{' : '[');
        case 0xDCu: return (uint8_t)(shifted ? '|' : '\\');
        case 0xDDu: return (uint8_t)(shifted ? '}' : ']');
        case 0xDEu: return (uint8_t)(shifted ? '"' : '\'');
        default:    return 0u;
    }
}

static void u32_MapVirtualKeyExA(CPU *c) {
    uint32_t code = GTA4_ARG(c, 0);
    uint32_t map  = GTA4_ARG(c, 1);
    if (map == 2u) { /* MAPVK_VK_TO_CHAR */
        GTA4_RET_STDCALL(c, 3, (uint32_t)us_ansi_vk_to_char(code, 1));
        return;
    }
    if (map == 0u || map == 4u) { /* MAPVK_VK_TO_VSC */
        static const uint8_t kAlphaScan[26] = {
            0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,
            0x31,0x18,0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C
        };
        if (code >= 'A' && code <= 'Z') { GTA4_RET_STDCALL(c, 3, kAlphaScan[code - 'A']); return; }
        if (code >= '1' && code <= '9') { GTA4_RET_STDCALL(c, 3, 0x02u + (code - '1')); return; }
        if (code == '0') { GTA4_RET_STDCALL(c, 3, 0x0Bu); return; }
        if (code == 0x0Du) { GTA4_RET_STDCALL(c, 3, 0x1Cu); return; }
        if (code == 0x1Bu) { GTA4_RET_STDCALL(c, 3, 0x01u); return; }
        if (code == 0x20u) { GTA4_RET_STDCALL(c, 3, 0x39u); return; }
    }
    GTA4_RET_STDCALL(c, 3, code);
}

static void u32_ToAsciiEx(CPU *c) {
    uint32_t vk       = GTA4_ARG(c, 0);
    uint32_t state_va = GTA4_ARG(c, 2);
    uint32_t out_va   = GTA4_ARG(c, 3);
    int shifted = (state_va && ((rd8(state_va + 0x10u) & 0x80u) || (rd8(state_va + 0xA0u) & 0x80u))) ? 1 : 0;
    uint8_t ch = us_ansi_vk_to_char(vk, shifted);
    if (ch && out_va) {
        wr16(out_va, ch);
        GTA4_RET_STDCALL(c, 6, 1u);
        return;
    }
    GTA4_RET_STDCALL(c, 6, 0u);
}

static void u32_ToUnicodeEx(CPU *c) {
    uint32_t vk       = GTA4_ARG(c, 0);
    uint32_t state_va = GTA4_ARG(c, 2);
    uint32_t out_va   = GTA4_ARG(c, 3);
    int32_t  cch      = (int32_t)GTA4_ARG(c, 4);
    int shifted = (state_va && ((rd8(state_va + 0x10u) & 0x80u) || (rd8(state_va + 0xA0u) & 0x80u))) ? 1 : 0;
    uint8_t ch = us_ansi_vk_to_char(vk, shifted);
    if (ch && out_va && cch > 0) {
        wr16(out_va, ch);
        if (cch > 1) wr16(out_va + 2u, 0u);
        GTA4_RET_STDCALL(c, 7, 1u);
        return;
    }
    GTA4_RET_STDCALL(c, 7, 0u);
}

static void u32_GetMessageExtraInfo(CPU *c) { GTA4_RET_STDCALL(c, 0, 0u); }
static void u32_SendInput(CPU *c)           { GTA4_RET_STDCALL(c, 3, GTA4_ARG(c, 0)); }
static void u32_SetWindowsHookExA(CPU *c)   { GTA4_RET_STDCALL(c, 4, g_next_hook++); }
static void u32_UnhookWindowsHookEx(CPU *c) { GTA4_RET_STDCALL(c, 1, 1u); }
static void u32_CallNextHookEx(CPU *c)      { GTA4_RET_STDCALL(c, 4, 0u); }

void gta4_user32_reset(void) {
    pthread_mutex_lock(&g_u32_wnd_lock);
    memset(g_classes, 0, sizeof(g_classes));
    memset(g_hwnds, 0, sizeof(g_hwnds));
    g_next_atom       = 0xC001u;
    g_next_hwnd       = 0x00200010u;
    g_next_hook       = 0x00410001u;
    g_next_hdc        = 0x00310002u;
    g_cursor_show_cnt = -1;
    g_capture_hwnd    = 0u;
    g_focus_hwnd      = 0u;
    pthread_mutex_unlock(&g_u32_wnd_lock);

    pthread_mutex_lock(&g_msg_lock);
    g_posted_quit      = 0;
    g_posted_quit_code = 0u;
    memset(g_msg_q, 0, sizeof(g_msg_q));
    g_msg_head = 0u;
    g_msg_cnt  = 0u;
    pthread_mutex_unlock(&g_msg_lock);
}

/* ============================================================================
 * GDI32.dll (5 imports)
 * ============================================================================ */
static void gdi32_GetStockObject(CPU *c) {
    GTA4_RET_STDCALL(c, 1, 0x00300000u + GTA4_ARG(c, 0));
}

static void gdi32_CreateDCA(CPU *c) {
    GTA4_RET_STDCALL(c, 4, g_next_hdc++);
}

static void gdi32_DeleteDC(CPU *c) {
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void gdi32_GetDeviceCaps(CPU *c) {
    int32_t idx = (int32_t)GTA4_ARG(c, 1);
    uint32_t dw = 1920u, dh = 1080u;
    gta4_user32_get_display_size(&dw, &dh);
    uint32_t val = 0u;
    switch (idx) {
        case 2:   val = 1u;    break; /* TECHNOLOGY: DT_RASDISPLAY */
        case 8:   val = dw;    break; /* HORZRES */
        case 10:  val = dh;    break; /* VERTRES */
        case 12:  val = 32u;   break; /* BITSPIXEL */
        case 14:  val = 1u;    break; /* PLANES */
        case 88:  val = 96u;   break; /* LOGPIXELSX */
        case 90:  val = 96u;   break; /* LOGPIXELSY */
        case 116: val = 60u;   break; /* VREFRESH (60 Hz) */
        case 117: val = dh;    break; /* DESKTOPVERTRES */
        case 118: val = dw;    break; /* DESKTOPHORZRES */
        default:  val = 0u;    break;
    }
    GTA4_RET_STDCALL(c, 2, val);
}

static void gdi32_ExtEscape(CPU *c) {
    /* Return -1 so RAGE falls back cleanly from D3DKMT escapes to IDirect3D9 */
    GTA4_RET_STDCALL(c, 6, 0xFFFFFFFFu);
}

/* ============================================================================
 * Registration (53 USER32 + 5 GDI32 = 58 imports)
 * ============================================================================ */
void gta4_register_user32_gdi32_shims(void) {
#define REG_U32(fn) gta4_register_import("USER32.dll", #fn, u32_##fn)
    REG_U32(AdjustWindowRect);
    REG_U32(CallNextHookEx);
    REG_U32(CharLowerBuffA);
    REG_U32(CreateWindowExA);
    REG_U32(DefWindowProcA);
    REG_U32(DefWindowProcW);
    REG_U32(DestroyWindow);
    REG_U32(DispatchMessageA);
    REG_U32(EnumDisplayDevicesA);
    REG_U32(GetClientRect);
    REG_U32(GetDC);
    REG_U32(GetDesktopWindow);
    REG_U32(GetKeyboardLayout);
    REG_U32(GetKeyboardLayoutNameA);
    REG_U32(GetKeyboardState);
    REG_U32(GetKeyboardType);
    REG_U32(GetMessageExtraInfo);
    REG_U32(GetParent);
    REG_U32(GetSystemMetrics);
    REG_U32(GetWindowInfo);
    REG_U32(IsIconic);
    REG_U32(IsWindow);
    REG_U32(IsWindowUnicode);
    REG_U32(LoadCursorA);
    REG_U32(LoadIconA);
    REG_U32(LoadKeyboardLayoutA);
    REG_U32(MapVirtualKeyExA);
    REG_U32(MessageBoxA);
    REG_U32(MessageBoxW);
    REG_U32(MoveWindow);
    REG_U32(PeekMessageA);
    REG_U32(RegisterClassA);
    REG_U32(ReleaseCapture);
    REG_U32(ReleaseDC);
    REG_U32(SendInput);
    REG_U32(SendMessageA);
    REG_U32(SetCapture);
    REG_U32(SetFocus);
    REG_U32(SetRect);
    REG_U32(SetWindowLongA);
    REG_U32(SetWindowPos);
    REG_U32(SetWindowTextA);
    REG_U32(SetWindowsHookExA);
    REG_U32(ShowCursor);
    REG_U32(ShowWindow);
    REG_U32(SystemParametersInfoA);
    REG_U32(ToAsciiEx);
    REG_U32(ToUnicodeEx);
    REG_U32(TranslateMessage);
    REG_U32(UnhookWindowsHookEx);
    REG_U32(UnregisterClassA);
    REG_U32(UpdateWindow);
    REG_U32(wsprintfA);
#undef REG_U32

#define REG_GDI(fn) gta4_register_import("GDI32.dll", #fn, gdi32_##fn)
    REG_GDI(CreateDCA);
    REG_GDI(DeleteDC);
    REG_GDI(ExtEscape);
    REG_GDI(GetDeviceCaps);
    REG_GDI(GetStockObject);
#undef REG_GDI
}
