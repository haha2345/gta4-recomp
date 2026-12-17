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
#define GTA4_MSG_QUEUE_CAP   256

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
#if defined(__ANDROID__)
static int32_t         g_cursor_show_cnt  = -1; /* Always hidden on handheld */
#else
static int32_t         g_cursor_show_cnt  = 0;  /* Desktop starts visible (0) per Win32 spec */
#endif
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
    /* Coalesce consecutive WM_MOUSEMOVE events for the same window to keep queue responsive */
    if (msg == 0x0200u && g_msg_cnt > 0u) {
        uint32_t last = (g_msg_head + g_msg_cnt - 1u) % GTA4_MSG_QUEUE_CAP;
        if (g_msg_q[last].hwnd == hwnd && g_msg_q[last].msg == 0x0200u) {
            g_msg_q[last].wparam = wparam;
            g_msg_q[last].lparam = lparam;
            pthread_mutex_unlock(&g_msg_lock);
            return;
        }
    }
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

static void resolve_client_size_and_style(uint32_t hwnd, int32_t *out_w, int32_t *out_h,
                                          uint32_t *out_style, uint32_t *out_exs) {
    uint32_t hook_w = 0u, hook_h = 0u;
    int got_hook = 0;
    pthread_mutex_lock(&g_hooks_lock);
    int (*cs_fn)(uint32_t, uint32_t *, uint32_t *) = g_win_hooks.get_window_client_size;
    pthread_mutex_unlock(&g_hooks_lock);
    if (cs_fn && cs_fn(hwnd, &hook_w, &hook_h) == 0 && hook_w > 0u && hook_h > 0u) {
        got_hook = 1;
    }

    uint32_t dw = 1920u, dh = 1080u;
    if (!got_hook) gta4_user32_get_display_size(&dw, &dh);

    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd_locked(hwnd);
    int32_t cw = got_hook ? (int32_t)hook_w : ((w && w->w > 0) ? w->w : (int32_t)dw);
    int32_t ch = got_hook ? (int32_t)hook_h : ((w && w->h > 0) ? w->h : (int32_t)dh);
    uint32_t st = w ? w->style : 0x90000000u;
    uint32_t ex = w ? w->exstyle : 0u;
    pthread_mutex_unlock(&g_u32_wnd_lock);

    if (out_w) *out_w = cw;
    if (out_h) *out_h = ch;
    if (out_style) *out_style = st;
    if (out_exs) *out_exs = ex;
}

static void u32_GetClientRect(CPU *c) {
    uint32_t hwnd = GTA4_ARG(c, 0);
    uint32_t rc   = GTA4_ARG(c, 1);
    int32_t cw = 0, ch = 0;
    resolve_client_size_and_style(hwnd, &cw, &ch, NULL, NULL);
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
    int32_t cw = 0, ch = 0;
    uint32_t style = 0x90000000u, exs = 0u;
    resolve_client_size_and_style(hwnd, &cw, &ch, &style, &exs);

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
#if defined(__ANDROID__)
    if (bshow) {
        if (g_cursor_show_cnt < -1) g_cursor_show_cnt++;
    } else {
        g_cursor_show_cnt--;
    }
    int32_t cnt = g_cursor_show_cnt;
#else
    pthread_mutex_lock(&g_u32_wnd_lock);
    if (bshow) g_cursor_show_cnt++;
    else       g_cursor_show_cnt--;
    int32_t cnt = g_cursor_show_cnt;
    pthread_mutex_unlock(&g_u32_wnd_lock);

    pthread_mutex_lock(&g_hooks_lock);
    void (*sc_fn)(int) = g_win_hooks.on_show_cursor;
    pthread_mutex_unlock(&g_hooks_lock);
    if (sc_fn) sc_fn(cnt >= 0 ? 1 : 0);
#endif
    GTA4_RET_STDCALL(c, 1, (uint32_t)cnt);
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
#ifdef __APPLE__
    snprintf((char *)GTA4_PTR(dd_va + 36u),  128, "Apple Silicon GPU");
    wr32(dd_va + 164u, 0x00000005u); /* DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_PRIMARY_DEVICE */
    snprintf((char *)GTA4_PTR(dd_va + 168u), 128, "PCI\\VEN_106B&DEV_0001");
#else
    snprintf((char *)GTA4_PTR(dd_va + 36u),  128, "RP6 Adreno 740 Turnip");
    wr32(dd_va + 164u, 0x00000005u); /* DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_PRIMARY_DEVICE */
    snprintf((char *)GTA4_PTR(dd_va + 168u), 128, "PCI\\VEN_5143&DEV_0740");
#endif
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
    if (st_va) {
        pthread_mutex_lock(&g_hooks_lock);
        void (*vk_fn)(uint8_t[256]) = g_win_hooks.get_vk_keyboard_state;
        pthread_mutex_unlock(&g_hooks_lock);
        if (vk_fn) {
            vk_fn((uint8_t *)GTA4_PTR(st_va));
        } else {
            memset(GTA4_PTR(st_va), 0, 256);
        }
    }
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
    if (vk >= 0x60u && vk <= 0x69u) {
        return (uint8_t)('0' + (vk - 0x60u));
    }
    switch (vk) {
        case 0x08u: return '\b';
        case 0x09u: return '\t';
        case 0x0Du: return '\r';
        case 0x1Bu: return 0x1Bu;
        case 0x20u: return ' ';
        case 0x6Au: return '*';
        case 0x6Bu: return '+';
        case 0x6Du: return '-';
        case 0x6Eu: return '.';
        case 0x6Fu: return '/';
        case 0x92u: return '=';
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
        case 0xE2u: return (uint8_t)(shifted ? '|' : '\\');
        default:    return 0u;
    }
}

static uint32_t vk_to_vsc(uint32_t vk, int extended_ex) {
    static const uint8_t kAlphaScan[26] = {
        0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,
        0x31,0x18,0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C
    };
    if (vk >= 'A' && vk <= 'Z') return kAlphaScan[vk - 'A'];
    if (vk >= '1' && vk <= '9') return 0x02u + (vk - '1');
    if (vk >= 0x70u && vk <= 0x79u) return 0x3Bu + (vk - 0x70u); /* F1..F10 */
    switch (vk) {
        case '0':    return 0x0Bu;
        case 0x08u:  return 0x0Eu; /* VK_BACK */
        case 0x09u:  return 0x0Fu; /* VK_TAB */
        case 0x0Du:  return 0x1Cu; /* VK_RETURN */
        case 0x10u:  return 0x2Au; /* VK_SHIFT */
        case 0xA0u:  return 0x2Au; /* VK_LSHIFT */
        case 0xA1u:  return 0x36u; /* VK_RSHIFT */
        case 0x11u:  return 0x1Du; /* VK_CONTROL */
        case 0xA2u:  return 0x1Du; /* VK_LCONTROL */
        case 0xA3u:  return extended_ex ? 0xE01Du : 0x1Du; /* VK_RCONTROL */
        case 0x12u:  return 0x38u; /* VK_MENU */
        case 0xA4u:  return 0x38u; /* VK_LMENU */
        case 0xA5u:  return extended_ex ? 0xE038u : 0x38u; /* VK_RMENU */
        case 0x13u:  return 0x45u; /* VK_PAUSE */
        case 0x14u:  return 0x3Au; /* VK_CAPITAL */
        case 0x1Bu:  return 0x01u; /* VK_ESCAPE */
        case 0x20u:  return 0x39u; /* VK_SPACE */
        case 0x21u:  return extended_ex ? 0xE049u : 0x49u; /* VK_PRIOR */
        case 0x22u:  return extended_ex ? 0xE051u : 0x51u; /* VK_NEXT */
        case 0x23u:  return extended_ex ? 0xE04Fu : 0x4Fu; /* VK_END */
        case 0x24u:  return extended_ex ? 0xE047u : 0x47u; /* VK_HOME */
        case 0x25u:  return extended_ex ? 0xE04Bu : 0x4Bu; /* VK_LEFT */
        case 0x26u:  return extended_ex ? 0xE048u : 0x48u; /* VK_UP */
        case 0x27u:  return extended_ex ? 0xE04Du : 0x4Du; /* VK_RIGHT */
        case 0x28u:  return extended_ex ? 0xE050u : 0x50u; /* VK_DOWN */
        case 0x2Cu:  return extended_ex ? 0xE037u : 0x37u; /* VK_SNAPSHOT */
        case 0x2Du:  return extended_ex ? 0xE052u : 0x52u; /* VK_INSERT */
        case 0x2Eu:  return extended_ex ? 0xE053u : 0x53u; /* VK_DELETE */
        case 0x5Bu:  return extended_ex ? 0xE05Bu : 0x5Bu; /* VK_LWIN */
        case 0x5Cu:  return extended_ex ? 0xE05Cu : 0x5Cu; /* VK_RWIN */
        case 0x5Du:  return extended_ex ? 0xE05Du : 0x5Du; /* VK_APPS */
        case 0x60u:  return 0x52u; /* VK_NUMPAD0 */
        case 0x61u:  return 0x4Fu; /* VK_NUMPAD1 */
        case 0x62u:  return 0x50u; /* VK_NUMPAD2 */
        case 0x63u:  return 0x51u; /* VK_NUMPAD3 */
        case 0x64u:  return 0x4Bu; /* VK_NUMPAD4 */
        case 0x65u:  return 0x4Cu; /* VK_NUMPAD5 */
        case 0x66u:  return 0x4Du; /* VK_NUMPAD6 */
        case 0x67u:  return 0x47u; /* VK_NUMPAD7 */
        case 0x68u:  return 0x48u; /* VK_NUMPAD8 */
        case 0x69u:  return 0x49u; /* VK_NUMPAD9 */
        case 0x6Au:  return 0x37u; /* VK_MULTIPLY */
        case 0x6Bu:  return 0x4Eu; /* VK_ADD */
        case 0x6Du:  return 0x4Au; /* VK_SUBTRACT */
        case 0x6Eu:  return 0x53u; /* VK_DECIMAL */
        case 0x6Fu:  return extended_ex ? 0xE035u : 0x35u; /* VK_DIVIDE */
        case 0x7Au:  return 0x57u; /* VK_F11 */
        case 0x7Bu:  return 0x58u; /* VK_F12 */
        case 0x90u:  return 0x45u; /* VK_NUMLOCK */
        case 0x91u:  return 0x46u; /* VK_SCROLL */
        case 0xBAu:  return 0x27u; /* ;: */
        case 0xBBu:  return 0x0Du; /* =+ */
        case 0xBCu:  return 0x33u; /* ,< */
        case 0xBDu:  return 0x0Cu; /* -_ */
        case 0xBEu:  return 0x34u; /* .> */
        case 0xBFu:  return 0x35u; /* /? */
        case 0xC0u:  return 0x29u; /* `~ */
        case 0xDBu:  return 0x1Au; /* [{ */
        case 0xDCu:  return 0x2Bu; /* \| */
        case 0xDDu:  return 0x1Bu; /* ]} */
        case 0xDEu:  return 0x28u; /* '" */
        case 0xE2u:  return 0x56u; /* OEM_102 */
        default:     return 0u;
    }
}

static uint32_t vsc_to_vk(uint32_t sc, int ex) {
    uint32_t low = sc & 0xFFu;
    int is_e0 = ((sc >> 8) == 0xE0u) ? 1 : 0;
    if (is_e0) {
        switch (low) {
            case 0x1Cu: return 0x0Du; /* KP_ENTER -> VK_RETURN */
            case 0x1Du: return ex ? 0xA3u : 0x11u;
            case 0x35u: return 0x6Fu; /* VK_DIVIDE */
            case 0x37u: return 0x2Cu; /* VK_SNAPSHOT */
            case 0x38u: return ex ? 0xA5u : 0x12u;
            case 0x47u: return 0x24u;
            case 0x48u: return 0x26u;
            case 0x49u: return 0x21u;
            case 0x4Bu: return 0x25u;
            case 0x4Du: return 0x27u;
            case 0x4Fu: return 0x23u;
            case 0x50u: return 0x28u;
            case 0x51u: return 0x22u;
            case 0x52u: return 0x2Du;
            case 0x53u: return 0x2Eu;
            case 0x5Bu: return 0x5Bu;
            case 0x5Cu: return 0x5Cu;
            case 0x5Du: return 0x5Du;
            default:    break;
        }
    }
    static const uint8_t kVscToVk[0x59] = {
        0x00, 0x1B, '1',  '2',  '3',  '4',  '5',  '6',  '7',  '8',  '9',  '0',  0xBD, 0xBB, 0x08, 0x09,
        'Q',  'W',  'E',  'R',  'T',  'Y',  'U',  'I',  'O',  'P',  0xDB, 0xDD, 0x0D, 0x11, 'A',  'S',
        'D',  'F',  'G',  'H',  'J',  'K',  'L',  0xBA, 0xDE, 0xC0, 0x10, 0xDC, 'Z',  'X',  'C',  'V',
        'B',  'N',  'M',  0xBC, 0xBE, 0xBF, 0x10, 0x6A, 0x12, 0x20, 0x14, 0x70, 0x71, 0x72, 0x73, 0x74,
        0x75, 0x76, 0x77, 0x78, 0x79, 0x90, 0x91, 0x67, 0x68, 0x69, 0x6D, 0x64, 0x65, 0x66, 0x6B, 0x61,
        0x62, 0x63, 0x60, 0x6E, 0x00, 0x00, 0xE2, 0x7A, 0x7B
    };
    if (low < sizeof(kVscToVk)) {
        uint32_t vk = kVscToVk[low];
        if (ex) {
            if (low == 0x1Du) return 0xA2u;
            if (low == 0x2Au) return 0xA0u;
            if (low == 0x36u) return 0xA1u;
            if (low == 0x38u) return 0xA4u;
        }
        return vk;
    }
    return 0u;
}

static void u32_MapVirtualKeyExA(CPU *c) {
    uint32_t code = GTA4_ARG(c, 0);
    uint32_t map  = GTA4_ARG(c, 1);
    if (map == 2u) { /* MAPVK_VK_TO_CHAR */
        uint8_t ch = (code >= 'A' && code <= 'Z') ? (uint8_t)code : us_ansi_vk_to_char(code, 0);
        GTA4_RET_STDCALL(c, 3, (uint32_t)ch);
        return;
    }
    if (map == 0u || map == 4u) { /* MAPVK_VK_TO_VSC / MAPVK_VK_TO_VSC_EX */
        GTA4_RET_STDCALL(c, 3, vk_to_vsc(code, map == 4u));
        return;
    }
    if (map == 1u || map == 3u) { /* MAPVK_VSC_TO_VK / MAPVK_VSC_TO_VK_EX */
        GTA4_RET_STDCALL(c, 3, vsc_to_vk(code, map == 3u));
        return;
    }
    GTA4_RET_STDCALL(c, 3, 0u);
}

static void u32_ToAsciiEx(CPU *c) {
    uint32_t vk       = GTA4_ARG(c, 0);
    uint32_t state_va = GTA4_ARG(c, 2);
    uint32_t out_va   = GTA4_ARG(c, 3);
    int shifted = (state_va && ((rd8(state_va + 0x10u) & 0x80u) ||
                                (rd8(state_va + 0xA0u) & 0x80u) ||
                                (rd8(state_va + 0xA1u) & 0x80u))) ? 1 : 0;
    int caps    = (state_va && (rd8(state_va + 0x14u) & 0x01u)) ? 1 : 0;
    int eff     = (vk >= 'A' && vk <= 'Z') ? (shifted ^ caps) : shifted;
    uint8_t ch  = us_ansi_vk_to_char(vk, eff);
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
    int shifted = (state_va && ((rd8(state_va + 0x10u) & 0x80u) ||
                                (rd8(state_va + 0xA0u) & 0x80u) ||
                                (rd8(state_va + 0xA1u) & 0x80u))) ? 1 : 0;
    int caps    = (state_va && (rd8(state_va + 0x14u) & 0x01u)) ? 1 : 0;
    int eff     = (vk >= 'A' && vk <= 'Z') ? (shifted ^ caps) : shifted;
    uint8_t ch  = us_ansi_vk_to_char(vk, eff);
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
#if defined(__ANDROID__)
    g_cursor_show_cnt = -1;
#else
    g_cursor_show_cnt = 0;
#endif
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
