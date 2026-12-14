/*
 * runtime/win32/offline_trilogy_shim.c
 *
 * Clean-room offline HLE shims for:
 *   1. Offline Steamworks (steam_api.dll, STEAMAPPS_INTERFACE_VERSION008) &
 *      offline RGSC profile/persistence layer with full Trilogy episode
 *      unlocking (GTA IV, The Lost and Damned [TLAD], The Ballad of Gay Tony [TBoGT]).
 *   2. Dynamic GPU probe stubs (nvapi.dll, atiadlxx.dll, atiadlxy.dll, dxgi.dll,
 *      d3d10.dll, d3d10_1.dll, ddraw.dll) uniformly reporting 2048 MiB VRAM
 *      and "Adreno 740".
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "win32_common.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define GTA4_STEAM_APP_ID        12210u
#define GTA4_EFLC_APP_ID         12220u
#define GTA4_TLAD_DLC_ID         12211u
#define GTA4_TBOGT_DLC_ID        12212u
#define GTA4_VRAM_BYTES          (2048u * 1024u * 1024u) /* 2048 MiB (0x80000000) */
#define GTA4_VRAM_KIB            (2048u * 1024u)         /* 2,097,152 KiB */

#define GTA4_CB_USER_STATS_RECV   1101
#define GTA4_CB_USER_STATS_STORED 1102
#define GTA4_MAX_STEAM_CBS        32
#define GTA4_MAX_ACHS             128
#define GTA4_MAX_STATS            64

typedef struct {
    int      used;
    uint32_t obj_va;
    int32_t  cb_id;
} steam_cb_entry_t;

typedef struct {
    char     name[64];
    uint8_t  achieved;
    uint32_t unlock_time;
} gta4_ach_entry_t;

typedef struct {
    char     name[64];
    uint32_t raw_bits;
} gta4_stat_entry_t;

static steam_cb_entry_t g_steam_cbs[GTA4_MAX_STEAM_CBS];
static int g_pending_stats_recv   = 0;
static int g_pending_stats_stored = 0;

static uint32_t g_steam_apps_obj       = 0u;
static uint32_t g_steam_user_obj       = 0u;
static uint32_t g_steam_user_stats_obj = 0u;
static uint32_t g_steam_utils_obj      = 0u;
static uint32_t g_steam_friends_obj    = 0u;
static uint32_t g_steam_lang_va        = 0u;
static uint32_t g_steam_persona_va     = 0u;
static uint32_t g_steam_cb_buf_va      = 0u;

static pthread_mutex_t   g_stats_mtx    = PTHREAD_MUTEX_INITIALIZER;
static gta4_ach_entry_t  g_achs[GTA4_MAX_ACHS];
static int               g_ach_count    = 0;
static gta4_stat_entry_t g_stats[GTA4_MAX_STATS];
static int               g_stat_count   = 0;
static int               g_stats_loaded = 0;

static void rgsc_get_profile_path(char *out, size_t cap) {
    char save_dir[1024];
    gta4_win32_get_save_dir(save_dir, sizeof(save_dir));
    snprintf(out, cap, "%s/offline_profile.ini", save_dir);
}

static void stats_load_locked(void) {
    if (g_stats_loaded) return;
    g_stats_loaded = 1;
    g_ach_count    = 0;
    g_stat_count   = 0;

    char path[1088];
    rgsc_get_profile_path(path, sizeof(path));
    (void)gta4_atomic_recover_file(path);
    FILE *fp = fopen(path, "r");
    if (!fp) return;

    int sec = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0u && (line[len - 1u] == '\n' || line[len - 1u] == '\r' ||
                            line[len - 1u] == ' '  || line[len - 1u] == '\t')) {
            line[--len] = '\0';
        }
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!p[0] || p[0] == '#' || p[0] == ';') continue;
        if (p[0] == '[') {
            if (strncasecmp(p, "[Achievements]", 14) == 0) sec = 1;
            else if (strncasecmp(p, "[Stats]", 7) == 0) sec = 2;
            else sec = 0;
            continue;
        }
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = p;
        char *v = eq + 1;
        size_t klen = strlen(k);
        while (klen > 0u && (k[klen - 1u] == ' ' || k[klen - 1u] == '\t')) k[--klen] = '\0';
        while (*v == ' ' || *v == '\t') v++;
        if (!k[0]) continue;

        if (sec == 1 && g_ach_count < GTA4_MAX_ACHS) {
            unsigned int ach = 0u;
            unsigned long ts = 0ul;
            if (sscanf(v, "%u,%lu", &ach, &ts) >= 1) {
                gta4_ach_entry_t *e = &g_achs[g_ach_count++];
                snprintf(e->name, sizeof(e->name), "%s", k);
                e->achieved    = (ach != 0u) ? 1u : 0u;
                e->unlock_time = (uint32_t)ts;
            }
        } else if (sec == 2 && g_stat_count < GTA4_MAX_STATS) {
            gta4_stat_entry_t *e = &g_stats[g_stat_count++];
            snprintf(e->name, sizeof(e->name), "%s", k);
            e->raw_bits = (uint32_t)strtoul(v, NULL, 0);
        }
    }
    fclose(fp);
}

static void stats_save_locked(void) {
    char path[1088];
    rgsc_get_profile_path(path, sizeof(path));

    char buf[16384];
    size_t pos = 0u;
    int n = snprintf(buf + pos, sizeof(buf) - pos,
                     "[Profile]\nName=OfflinePlayer\nSignedIn=1\nEpisodes=IV,TLAD,TBoGT\n\n[Achievements]\n");
    if (n > 0) pos += (size_t)n;
    for (int i = 0; i < g_ach_count && pos + 96u < sizeof(buf); ++i) {
        n = snprintf(buf + pos, sizeof(buf) - pos, "%s=%u,%u\n",
                     g_achs[i].name, (unsigned)g_achs[i].achieved, g_achs[i].unlock_time);
        if (n > 0) pos += (size_t)n;
    }
    n = snprintf(buf + pos, sizeof(buf) - pos, "\n[Stats]\n");
    if (n > 0) pos += (size_t)n;
    for (int i = 0; i < g_stat_count && pos + 96u < sizeof(buf); ++i) {
        n = snprintf(buf + pos, sizeof(buf) - pos, "%s=0x%08X\n",
                     g_stats[i].name, g_stats[i].raw_bits);
        if (n > 0) pos += (size_t)n;
    }
    (void)gta4_atomic_write_file(path, buf, pos);
}

/* ============================================================================
 * Steamworks Offline Interfaces (STEAMAPPS_INTERFACE_VERSION008 & Trilogy Unlock)
 * ============================================================================ */
static void st_this_ret0_0(CPU *c) { GTA4_RET_THISCALL(c, 0, 0u); }
static void st_this_ret0_1(CPU *c) { GTA4_RET_THISCALL(c, 1, 0u); }
static void st_this_ret0_2(CPU *c) { GTA4_RET_THISCALL(c, 2, 0u); }
static void st_this_ret0_3(CPU *c) { GTA4_RET_THISCALL(c, 3, 0u); }
static void st_this_ret0_4(CPU *c) { GTA4_RET_THISCALL(c, 4, 0u); }
static void st_this_ret1_0(CPU *c) { GTA4_RET_THISCALL(c, 0, 1u); }
static void st_this_ret1_1(CPU *c) { GTA4_RET_THISCALL(c, 1, 1u); }

static void st_apps_lang(CPU *c) {
    if (!g_steam_lang_va) g_steam_lang_va = gta4_guest_strdup("english");
    GTA4_RET_THISCALL(c, 0, g_steam_lang_va);
}

static void st_apps_get_dlc_count(CPU *c) {
    GTA4_RET_THISCALL(c, 0, 3u); /* IV + TLAD + TBoGT */
}

static void st_apps_get_dlc_data_by_index(CPU *c) {
    static const struct { uint32_t app_id; const char *name; } kEpisodes[3] = {
        { GTA4_STEAM_APP_ID, "Grand Theft Auto IV" },
        { GTA4_TLAD_DLC_ID,  "GTA IV: The Lost and Damned" },
        { GTA4_TBOGT_DLC_ID, "GTA IV: The Ballad of Gay Tony" }
    };
    int32_t  idx         = (int32_t)GTA4_ARG(c, 0);
    uint32_t p_appid     = GTA4_ARG(c, 1);
    uint32_t p_available = GTA4_ARG(c, 2);
    uint32_t p_name      = GTA4_ARG(c, 3);
    int32_t  cch_name    = (int32_t)GTA4_ARG(c, 4);

    if (idx < 0 || idx >= 3) {
        GTA4_RET_THISCALL(c, 5, 0u);
        return;
    }
    if (p_appid)     wr32(p_appid, kEpisodes[idx].app_id);
    if (p_available) wr8(p_available, 1u);
    if (p_name && cch_name > 0) {
        size_t len = strlen(kEpisodes[idx].name);
        if (len >= (size_t)cch_name) len = (size_t)cch_name - 1u;
        memcpy(GTA4_PTR(p_name), kEpisodes[idx].name, len);
        wr8(p_name + (uint32_t)len, 0u);
    }
    GTA4_RET_THISCALL(c, 5, 1u);
}

static void st_apps_is_dlc_installed(CPU *c) {
    (void)GTA4_ARG(c, 0);
    /* Unlock all GTA IV / TLAD / TBoGT episodes offline */
    GTA4_RET_THISCALL(c, 1, 1u);
}

static void st_utils_appid(CPU *c) {
    GTA4_RET_THISCALL(c, 0, GTA4_STEAM_APP_ID);
}

static void st_friends_persona(CPU *c) {
    if (!g_steam_persona_va) g_steam_persona_va = gta4_guest_strdup("OfflinePlayer");
    GTA4_RET_THISCALL(c, 0, g_steam_persona_va);
}

static void st_stats_req(CPU *c) {
    pthread_mutex_lock(&g_stats_mtx);
    stats_load_locked();
    pthread_mutex_unlock(&g_stats_mtx);
    g_pending_stats_recv = 1;
    GTA4_RET_THISCALL(c, 0, 1u);
}

static void st_stats_store(CPU *c) {
    pthread_mutex_lock(&g_stats_mtx);
    stats_load_locked();
    stats_save_locked();
    pthread_mutex_unlock(&g_stats_mtx);
    g_pending_stats_stored = 1;
    GTA4_RET_THISCALL(c, 0, 1u);
}

static void st_stats_get_stat(CPU *c) {
    uint32_t name_va = GTA4_ARG(c, 0);
    uint32_t p_val   = GTA4_ARG(c, 1);
    char name[64] = "";
    if (name_va) gta4_read_cstr(name_va, name, sizeof(name));
    uint32_t val = 0u;
    if (name[0]) {
        pthread_mutex_lock(&g_stats_mtx);
        stats_load_locked();
        for (int i = 0; i < g_stat_count; ++i) {
            if (strcmp(g_stats[i].name, name) == 0) { val = g_stats[i].raw_bits; break; }
        }
        pthread_mutex_unlock(&g_stats_mtx);
    }
    if (p_val) wr32(p_val, val);
    GTA4_RET_THISCALL(c, 2, 1u);
}

static void st_stats_set_stat(CPU *c) {
    uint32_t name_va  = GTA4_ARG(c, 0);
    uint32_t raw_bits = GTA4_ARG(c, 1);
    char name[64] = "";
    if (name_va) gta4_read_cstr(name_va, name, sizeof(name));
    if (name[0]) {
        pthread_mutex_lock(&g_stats_mtx);
        stats_load_locked();
        int found = -1;
        for (int i = 0; i < g_stat_count; ++i) {
            if (strcmp(g_stats[i].name, name) == 0) { found = i; break; }
        }
        if (found < 0 && g_stat_count < GTA4_MAX_STATS) {
            found = g_stat_count++;
            memset(&g_stats[found], 0, sizeof(g_stats[found]));
            snprintf(g_stats[found].name, sizeof(g_stats[found].name), "%s", name);
        }
        if (found >= 0) g_stats[found].raw_bits = raw_bits;
        pthread_mutex_unlock(&g_stats_mtx);
    }
    GTA4_RET_THISCALL(c, 2, 1u);
}

static void st_stats_get_ach(CPU *c) {
    uint32_t name_va = GTA4_ARG(c, 0);
    uint32_t p_ach   = GTA4_ARG(c, 1);
    char name[64] = "";
    if (name_va) gta4_read_cstr(name_va, name, sizeof(name));
    uint8_t val = 0u;
    if (name[0]) {
        pthread_mutex_lock(&g_stats_mtx);
        stats_load_locked();
        for (int i = 0; i < g_ach_count; ++i) {
            if (strcmp(g_achs[i].name, name) == 0) { val = g_achs[i].achieved ? 1u : 0u; break; }
        }
        pthread_mutex_unlock(&g_stats_mtx);
    }
    if (p_ach) wr8(p_ach, val);
    GTA4_RET_THISCALL(c, 2, 1u);
}

static void st_stats_set_ach(CPU *c) {
    uint32_t name_va = GTA4_ARG(c, 0);
    char name[64] = "";
    if (name_va) gta4_read_cstr(name_va, name, sizeof(name));
    if (name[0]) {
        pthread_mutex_lock(&g_stats_mtx);
        stats_load_locked();
        int found = -1;
        for (int i = 0; i < g_ach_count; ++i) {
            if (strcmp(g_achs[i].name, name) == 0) { found = i; break; }
        }
        if (found < 0 && g_ach_count < GTA4_MAX_ACHS) {
            found = g_ach_count++;
            memset(&g_achs[found], 0, sizeof(g_achs[found]));
            snprintf(g_achs[found].name, sizeof(g_achs[found].name), "%s", name);
        }
        if (found >= 0 && !g_achs[found].achieved) {
            g_achs[found].achieved    = 1u;
            g_achs[found].unlock_time = (uint32_t)time(NULL);
            stats_save_locked();
        }
        pthread_mutex_unlock(&g_stats_mtx);
    }
    GTA4_RET_THISCALL(c, 1, 1u);
}

static void st_stats_clear_ach(CPU *c) {
    uint32_t name_va = GTA4_ARG(c, 0);
    char name[64] = "";
    if (name_va) gta4_read_cstr(name_va, name, sizeof(name));
    if (name[0]) {
        pthread_mutex_lock(&g_stats_mtx);
        stats_load_locked();
        for (int i = 0; i < g_ach_count; ++i) {
            if (strcmp(g_achs[i].name, name) == 0) {
                g_achs[i].achieved    = 0u;
                g_achs[i].unlock_time = 0u;
                stats_save_locked();
                break;
            }
        }
        pthread_mutex_unlock(&g_stats_mtx);
    }
    GTA4_RET_THISCALL(c, 1, 1u);
}

static void st_stats_get_ach_time(CPU *c) {
    uint32_t name_va = GTA4_ARG(c, 0);
    uint32_t p_ach   = GTA4_ARG(c, 1);
    uint32_t p_time  = GTA4_ARG(c, 2);
    char name[64] = "";
    if (name_va) gta4_read_cstr(name_va, name, sizeof(name));
    uint8_t ach = 0u;
    uint32_t ts = 0u;
    if (name[0]) {
        pthread_mutex_lock(&g_stats_mtx);
        stats_load_locked();
        for (int i = 0; i < g_ach_count; ++i) {
            if (strcmp(g_achs[i].name, name) == 0) {
                ach = g_achs[i].achieved ? 1u : 0u;
                ts  = g_achs[i].unlock_time;
                break;
            }
        }
        pthread_mutex_unlock(&g_stats_mtx);
    }
    if (p_ach)  wr8(p_ach, ach);
    if (p_time) wr32(p_time, ts);
    GTA4_RET_THISCALL(c, 3, 1u);
}

static uint32_t make_steam_iface(const char *name, uint32_t slots) {
    uint32_t vtbl = gta4_com_alloc(slots * 4u);
    uint32_t obj  = gta4_com_alloc(16u);
    if (!vtbl || !obj) return 0u;

    for (uint32_t i = 0u; i < slots; ++i) {
        gta4_shim_fn fn = st_this_ret0_0;
        if (strcmp(name, "ISteamApps") == 0) {
            if (i == 0u) fn = st_this_ret1_0;
            else if (i == 4u) fn = st_apps_lang;
            else if (i == 6u) fn = st_this_ret1_1;
            else if (i == 7u) fn = st_apps_is_dlc_installed;
            else if (i == 10u) fn = st_apps_get_dlc_count;
            else if (i == 11u) fn = st_apps_get_dlc_data_by_index;
        } else if (strcmp(name, "ISteamUser") == 0) {
            if (i == 1u) fn = st_this_ret1_0; /* BLoggedOn */
        } else if (strcmp(name, "ISteamUtils") == 0) {
            if (i == 9u) fn = st_utils_appid;
        } else if (strcmp(name, "ISteamFriends") == 0) {
            if (i == 0u) fn = st_friends_persona;
        } else if (strcmp(name, "ISteamUserStats") == 0) {
            switch (i) {
                case 0:  fn = st_stats_req;         break;
                case 1:
                case 2:  fn = st_stats_get_stat;    break;
                case 3:
                case 4:  fn = st_stats_set_stat;    break;
                case 5:  fn = st_this_ret0_4;       break;
                case 6:  fn = st_stats_get_ach;     break;
                case 7:  fn = st_stats_set_ach;     break;
                case 8:  fn = st_stats_clear_ach;   break;
                case 9:  fn = st_stats_get_ach_time;break;
                case 10: fn = st_stats_store;       break;
                case 11: fn = st_this_ret0_1;       break;
                case 12: fn = st_this_ret0_2;       break;
                case 13: fn = st_this_ret0_3;       break;
                default: fn = st_this_ret0_0;       break;
            }
        }
        uint32_t th = gta4_register_com_method(name, "vmethod", fn);
        wr32(vtbl + i * 4u, th);
    }
    wr32(obj, vtbl);
    return obj;
}

static void ensure_steam_objects(void) {
    if (!g_steam_apps_obj)       g_steam_apps_obj       = make_steam_iface("ISteamApps", 24u);
    if (!g_steam_user_obj)       g_steam_user_obj       = make_steam_iface("ISteamUser", 24u);
    if (!g_steam_user_stats_obj) g_steam_user_stats_obj = make_steam_iface("ISteamUserStats", 40u);
    if (!g_steam_utils_obj)      g_steam_utils_obj      = make_steam_iface("ISteamUtils", 32u);
    if (!g_steam_friends_obj)    g_steam_friends_obj    = make_steam_iface("ISteamFriends", 16u);
}

static void dispatch_steam_callback(CPU *c, int32_t cb_id, const void *payload, uint32_t sz) {
    if (!g_steam_cb_buf_va) g_steam_cb_buf_va = gta4_heap_alloc(256u, 1);
    if (!g_steam_cb_buf_va) return;
    if (sz > 256u) sz = 256u;
    memset(GTA4_PTR(g_steam_cb_buf_va), 0, 256u);
    memcpy(GTA4_PTR(g_steam_cb_buf_va), payload, sz);

    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi;
    uint32_t saved_ebp = c->ebp, saved_ecx = c->ecx, saved_esp = c->esp;
    for (int i = 0; i < GTA4_MAX_STEAM_CBS; ++i) {
        if (!g_steam_cbs[i].used || g_steam_cbs[i].cb_id != cb_id) continue;
        uint32_t cb_obj = g_steam_cbs[i].obj_va;
        uint32_t vtbl   = rd32(cb_obj);
        uint32_t run_fn = rd32(vtbl + 4u);
        if (!run_fn) continue;
        c->ecx = cb_obj;
        push32(c, g_steam_cb_buf_va);
        push32(c, 0x0EFFFFFAu);
        dispatch(c, run_fn);
        c->esp = saved_esp;
    }
    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi;
    c->ebp = saved_ebp; c->ecx = saved_ecx;
}

static void st_SteamAPI_Init(CPU *c) {
    ensure_steam_objects();
    GTA4_RET_CDECL(c, 1u);
}

static void st_SteamAPI_Shutdown(CPU *c) { GTA4_RET_CDECL_VOID(c); }
static void st_SteamAPI_RestartAppIfNecessary(CPU *c) { GTA4_RET_CDECL(c, 0u); }
static void st_SteamAPI_IsSteamRunning(CPU *c)        { GTA4_RET_CDECL(c, 1u); }

static void st_SteamAPI_RunCallbacks(CPU *c) {
    if (g_pending_stats_recv) {
        g_pending_stats_recv = 0;
        struct { uint64_t game_id; int32_t result; uint64_t steam_id; } __attribute__((packed)) ev = {
            (uint64_t)GTA4_STEAM_APP_ID, 1, 0x0110000152503600ULL
        };
        dispatch_steam_callback(c, GTA4_CB_USER_STATS_RECV, &ev, (uint32_t)sizeof(ev));
    }
    if (g_pending_stats_stored) {
        g_pending_stats_stored = 0;
        struct { uint64_t game_id; int32_t result; } __attribute__((packed)) ev = {
            (uint64_t)GTA4_STEAM_APP_ID, 1
        };
        dispatch_steam_callback(c, GTA4_CB_USER_STATS_STORED, &ev, (uint32_t)sizeof(ev));
    }
    GTA4_RET_CDECL_VOID(c);
}

static void st_SteamAPI_RegisterCallback(CPU *c) {
    uint32_t cb_va = GTA4_ARG(c, 0);
    int32_t  cb_id = (int32_t)GTA4_ARG(c, 1);
    if (cb_va) {
        wr8(cb_va + 4u, (uint8_t)(rd8(cb_va + 4u) | 0x01u));
        wr32(cb_va + 8u, (uint32_t)cb_id);
        int free_slot = -1, updated = 0;
        for (int i = 0; i < GTA4_MAX_STEAM_CBS; ++i) {
            if (g_steam_cbs[i].used && g_steam_cbs[i].obj_va == cb_va) {
                g_steam_cbs[i].cb_id = cb_id;
                updated = 1;
                break;
            }
            if (free_slot < 0 && !g_steam_cbs[i].used) free_slot = i;
        }
        if (!updated && free_slot >= 0) {
            g_steam_cbs[free_slot].used   = 1;
            g_steam_cbs[free_slot].obj_va = cb_va;
            g_steam_cbs[free_slot].cb_id  = cb_id;
        }
    }
    GTA4_RET_CDECL_VOID(c);
}

static void st_SteamAPI_UnregisterCallback(CPU *c) {
    uint32_t cb_va = GTA4_ARG(c, 0);
    if (cb_va) {
        for (int i = 0; i < GTA4_MAX_STEAM_CBS; ++i) {
            if (g_steam_cbs[i].used && g_steam_cbs[i].obj_va == cb_va) g_steam_cbs[i].used = 0;
        }
        wr8(cb_va + 4u, (uint8_t)(rd8(cb_va + 4u) & ~0x01u));
    }
    GTA4_RET_CDECL_VOID(c);
}

static void st_SteamApps(CPU *c)      { ensure_steam_objects(); GTA4_RET_CDECL(c, g_steam_apps_obj); }
static void st_SteamUser(CPU *c)      { ensure_steam_objects(); GTA4_RET_CDECL(c, g_steam_user_obj); }
static void st_SteamUserStats(CPU *c) { ensure_steam_objects(); GTA4_RET_CDECL(c, g_steam_user_stats_obj); }
static void st_SteamUtils(CPU *c)     { ensure_steam_objects(); GTA4_RET_CDECL(c, g_steam_utils_obj); }
static void st_SteamFriends(CPU *c)   { ensure_steam_objects(); GTA4_RET_CDECL(c, g_steam_friends_obj); }

/* ============================================================================
 * Clean-Room Offline RGSC COM Interfaces (Ordinal_1 -> IRgsc & Subsystems)
 * ============================================================================ */
#define RGSC_NUM_IFACES 16u
#define RGSC_MAX_SLOTS  40u

static uint32_t g_rgsc_profile_name_va = 0u;
static uint32_t g_rgsc_objs[RGSC_NUM_IFACES];
static uint32_t g_rgsc_vtbls[RGSC_NUM_IFACES];
static uint8_t  g_rgsc_slot_logged[RGSC_NUM_IFACES][RGSC_MAX_SLOTS];

static const char *g_rgsc_iface_names[RGSC_NUM_IFACES] = {
    "IRgsc",            /* 0  -> 0x0238262C */
    "IRgscProfileMgr",  /* 1  -> 0x02382638 */
    "IRgscAchMgr",      /* 2  -> 0x02382630 */
    "IRgscCommerceMgr", /* 3  -> 0x02382650 */
    "IRgscUI",          /* 4  -> 0x02382654 */
    "IRgscPlayerMgr",   /* 5  -> 0x0238263C */
    "IRgscPresenceMgr", /* 6  -> 0x02382658 */
    "IRgscTaskMgr",     /* 7  -> 0x02382640 */
    "IRgscTitleId",     /* 8  -> 0x02382644 */
    "IRgscSub3",        /* 9  -> 0x0238265C */
    "IRgscFileSystem",  /* 10 -> 0x02382634 */
    "IRgscNetwork",     /* 11 -> 0x02382660 */
    "IRgscTelemetry",   /* 12 -> 0x02382664 */
    "IRgscSub4",        /* 13 -> 0x02382668 */
    "IRgscUISub1",      /* 14 -> 0x02382648 */
    "IRgscUISub2"       /* 15 -> 0x0238264C */
};

static int rgsc_iface_index_from_this(uint32_t this_va) {
    for (uint32_t i = 0; i < RGSC_NUM_IFACES; ++i) {
        if (g_rgsc_objs[i] == this_va) return (int)i;
    }
    return -1;
}

static void rgsc_unimpl_slot_common(CPU *c, uint32_t slot) {
    uint32_t this_va = GTA4_ARG(c, 0);
    int idx = rgsc_iface_index_from_this(this_va);
    if (idx >= 0 && slot < RGSC_MAX_SLOTS && !g_rgsc_slot_logged[idx][slot]) {
        g_rgsc_slot_logged[idx][slot] = 1u;
        uint32_t ret_va = c->esp ? rd32(c->esp) : 0u;
        fprintf(stderr, "[rgsc/COM] Unhandled %s::slot_%u(+0x%02X) ret=0x%08X a1=0x%08X a2=0x%08X\n",
                g_rgsc_iface_names[idx], slot, slot * 4u, ret_va, GTA4_ARG(c, 1), GTA4_ARG(c, 2));
    }
    GTA4_RET_STDCALL(c, 1, 0u);
}

#define DEF_RGSC_SLOT(N) static void rgsc_slot_##N(CPU *c) { rgsc_unimpl_slot_common(c, (N)); }
DEF_RGSC_SLOT(1)  DEF_RGSC_SLOT(2)  DEF_RGSC_SLOT(3)  DEF_RGSC_SLOT(4)
DEF_RGSC_SLOT(5)  DEF_RGSC_SLOT(6)  DEF_RGSC_SLOT(7)  DEF_RGSC_SLOT(8)
DEF_RGSC_SLOT(9)  DEF_RGSC_SLOT(10) DEF_RGSC_SLOT(11) DEF_RGSC_SLOT(12)
DEF_RGSC_SLOT(13) DEF_RGSC_SLOT(14) DEF_RGSC_SLOT(15) DEF_RGSC_SLOT(16)
DEF_RGSC_SLOT(17) DEF_RGSC_SLOT(18) DEF_RGSC_SLOT(19) DEF_RGSC_SLOT(20)
DEF_RGSC_SLOT(21) DEF_RGSC_SLOT(22) DEF_RGSC_SLOT(23) DEF_RGSC_SLOT(24)
DEF_RGSC_SLOT(25) DEF_RGSC_SLOT(26) DEF_RGSC_SLOT(27) DEF_RGSC_SLOT(28)
DEF_RGSC_SLOT(29) DEF_RGSC_SLOT(30) DEF_RGSC_SLOT(31) DEF_RGSC_SLOT(32)
DEF_RGSC_SLOT(33) DEF_RGSC_SLOT(34) DEF_RGSC_SLOT(35) DEF_RGSC_SLOT(36)
DEF_RGSC_SLOT(37) DEF_RGSC_SLOT(38) DEF_RGSC_SLOT(39)

static void com_qi(CPU *c);

static gta4_shim_fn g_rgsc_default_slots[RGSC_MAX_SLOTS] = {
    com_qi,       rgsc_slot_1,  rgsc_slot_2,  rgsc_slot_3,
    rgsc_slot_4,  rgsc_slot_5,  rgsc_slot_6,  rgsc_slot_7,
    rgsc_slot_8,  rgsc_slot_9,  rgsc_slot_10, rgsc_slot_11,
    rgsc_slot_12, rgsc_slot_13, rgsc_slot_14, rgsc_slot_15,
    rgsc_slot_16, rgsc_slot_17, rgsc_slot_18, rgsc_slot_19,
    rgsc_slot_20, rgsc_slot_21, rgsc_slot_22, rgsc_slot_23,
    rgsc_slot_24, rgsc_slot_25, rgsc_slot_26, rgsc_slot_27,
    rgsc_slot_28, rgsc_slot_29, rgsc_slot_30, rgsc_slot_31,
    rgsc_slot_32, rgsc_slot_33, rgsc_slot_34, rgsc_slot_35,
    rgsc_slot_36, rgsc_slot_37, rgsc_slot_38, rgsc_slot_39,
};

static void rgsc_com_init_5(CPU *c) {
    pthread_mutex_lock(&g_stats_mtx);
    stats_load_locked();
    pthread_mutex_unlock(&g_stats_mtx);
    fprintf(stderr, "[rgsc/COM] IRgsc::Init() -> S_OK (offline profile active)\n");
    GTA4_RET_STDCALL(c, 5, 0u);
}
static void rgsc_com_update_1(CPU *c)         { GTA4_RET_STDCALL(c, 1, 0u); }
static void rgsc_com_get_prof_1(CPU *c)       { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[1]); }
static void rgsc_com_get_ach_1(CPU *c)        { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[2]); }
static void rgsc_com_get_comm_1(CPU *c)       { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[3]); }
static void rgsc_com_get_ui_1(CPU *c)         { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[4]); }
static void rgsc_com_get_player_1(CPU *c)     { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[5]); }
static void rgsc_com_get_pres_1(CPU *c)       { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[6]); }
static void rgsc_com_get_task_1(CPU *c)       { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[7]); }
static void rgsc_com_get_title_1(CPU *c)      { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[8]); }
static void rgsc_com_get_sub3_1(CPU *c)       { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[9]); }
static void rgsc_com_get_fs_1(CPU *c)         { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[10]); }
static void rgsc_com_get_net_1(CPU *c)        { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[11]); }
static void rgsc_com_get_telem_1(CPU *c)      { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[12]); }
static void rgsc_com_get_sub4_1(CPU *c)       { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[13]); }

static void rgsc_ui_on_create_dev_3(CPU *c)  { GTA4_RET_STDCALL(c, 3, 0u); }
static void rgsc_ui_get_sub1_1(CPU *c)        { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[14]); }
static void rgsc_ui_get_sub2_1(CPU *c)        { GTA4_RET_STDCALL(c, 1, g_rgsc_objs[15]); }
static void rgsc_ui_set_win_2(CPU *c)         { GTA4_RET_STDCALL(c, 2, 0u); }
static void rgsc_ui_show_2(CPU *c)            { GTA4_RET_STDCALL(c, 2, 0u); }
static void rgsc_ui_on_msg_4(CPU *c)          { GTA4_RET_STDCALL(c, 4, 0u); }
static void rgsc_ui_is_visible_1(CPU *c)      { GTA4_RET_STDCALL(c, 1, 0u); }
static void rgsc_ui_set_flag_2(CPU *c)        { GTA4_RET_STDCALL(c, 2, 0u); }

static void rgsc_ach_is_ready_1(CPU *c)       { GTA4_RET_STDCALL(c, 1, 0u); }
static void rgsc_ach_read_2(CPU *c)           { GTA4_RET_STDCALL(c, 2, 0x80004005u); }
static void rgsc_telem_create_2(CPU *c)       { GTA4_RET_STDCALL(c, 2, g_rgsc_objs[12]); }

static void rgsc_fs_mount_3(CPU *c)           { GTA4_RET_STDCALL(c, 3, 0u); }
static void rgsc_task_dispatch_4(CPU *c)      { GTA4_RET_STDCALL(c, 4, 0u); }
static void rgsc_prof_is_signed_in_2(CPU *c)  { GTA4_RET_STDCALL(c, 2, 0u); } /* 0 -> sete=1 */
static void rgsc_prof_enum_10(CPU *c)         { GTA4_RET_STDCALL(c, 10, 0x80004005u); }
static void rgsc_prof_read_5(CPU *c)          { GTA4_RET_STDCALL(c, 5, 0x80004005u); }

static void ensure_rgsc_objects(void) {
    if (g_rgsc_objs[0]) return;
    for (uint32_t i = 0; i < RGSC_NUM_IFACES; ++i) {
        gta4_shim_fn fns[RGSC_MAX_SLOTS];
        memcpy(fns, g_rgsc_default_slots, sizeof(fns));
        if (i == 0u) {
            fns[3]  = rgsc_com_update_1;
            fns[4]  = rgsc_com_get_prof_1;
            fns[5]  = rgsc_com_get_ach_1;
            fns[6]  = rgsc_com_get_comm_1;
            fns[7]  = rgsc_com_get_ui_1;
            fns[8]  = rgsc_com_init_5;
            fns[9]  = rgsc_com_get_player_1;
            fns[10] = rgsc_com_get_pres_1;
            fns[11] = rgsc_com_get_task_1;
            fns[12] = rgsc_com_get_title_1;
            fns[15] = rgsc_com_get_sub3_1;
            fns[18] = rgsc_com_get_fs_1;
            fns[19] = rgsc_com_get_net_1;
            fns[20] = rgsc_com_get_telem_1;
            fns[21] = rgsc_com_get_sub4_1;
        } else if (i == 1u) {
            fns[1]  = rgsc_prof_enum_10;
            fns[2]  = rgsc_prof_read_5;
            fns[3]  = rgsc_prof_is_signed_in_2;
        } else if (i == 2u) {
            fns[1]  = rgsc_ach_is_ready_1;
            fns[2]  = rgsc_ach_is_ready_1;
            fns[3]  = rgsc_ach_read_2;
        } else if (i == 4u) {
            fns[4]  = rgsc_ui_on_create_dev_3;
            fns[12] = rgsc_ui_get_sub1_1;
            fns[13] = rgsc_ui_get_sub2_1;
            fns[18] = rgsc_ui_set_win_2;
            fns[19] = rgsc_ui_show_2;
            fns[20] = rgsc_ui_on_msg_4;
            fns[21] = rgsc_ui_is_visible_1;
            fns[22] = rgsc_ui_set_flag_2;
        } else if (i == 7u) {
            fns[3]  = rgsc_task_dispatch_4;
        } else if (i == 10u) {
            fns[1]  = rgsc_fs_mount_3;
        } else if (i == 12u) {
            fns[6]  = rgsc_telem_create_2;
        }
        g_rgsc_vtbls[i] = gta4_com_build_vtable(g_rgsc_iface_names[i], NULL, fns, RGSC_MAX_SLOTS);
        g_rgsc_objs[i]  = gta4_com_alloc(16u);
        if (g_rgsc_objs[i]) {
            wr32(g_rgsc_objs[i], g_rgsc_vtbls[i]);
            wr32(g_rgsc_objs[i] + 4u, 1u);
        }
    }
}

static void rgsc_GetInterface(CPU *c) {
    ensure_rgsc_objects();
    GTA4_RET_CDECL(c, g_rgsc_objs[0]);
}

static void rgsc_Init(CPU *c) {
    pthread_mutex_lock(&g_stats_mtx);
    stats_load_locked();
    pthread_mutex_unlock(&g_stats_mtx);
    GTA4_RET_STDCALL(c, 1, 1u);
}
static void rgsc_Shutdown(CPU *c)       { GTA4_RET_STDCALL(c, 0, 1u); }
static void rgsc_Update(CPU *c)         { GTA4_RET_STDCALL(c, 0, 1u); }
static void rgsc_IsSignedIn(CPU *c)     { GTA4_RET_STDCALL(c, 0, 1u); }
static void rgsc_IsOnline(CPU *c)       { GTA4_RET_STDCALL(c, 0, 0u); }
static void rgsc_GetProfileName(CPU *c) {
    if (!g_rgsc_profile_name_va) g_rgsc_profile_name_va = gta4_guest_strdup("OfflinePlayer");
    GTA4_RET_STDCALL(c, 0, g_rgsc_profile_name_va);
}
static void rgsc_IsEpisodeUnlocked(CPU *c) {
    (void)GTA4_ARG(c, 0);
    GTA4_RET_STDCALL(c, 1, 1u); /* IV / TLAD / TBoGT all unlocked */
}

/* ============================================================================
 * Dynamic GPU Query Stubs (nvapi / atiadlxx / dxgi / ddraw -> 2048 MiB VRAM)
 * ============================================================================ */
static uint32_t g_nv_init_va    = 0u;
static uint32_t g_nv_unload_va  = 0u;
static uint32_t g_nv_enum_va    = 0u;
static uint32_t g_nv_meminfo_va = 0u;

static void nv_Initialize(CPU *c) { GTA4_RET_CDECL(c, 0u); }
static void nv_Unload(CPU *c)     { GTA4_RET_CDECL(c, 0u); }
static void nv_EnumPhysicalGPUs(CPU *c) {
    uint32_t arr_va = GTA4_ARG(c, 0);
    uint32_t cnt_va = GTA4_ARG(c, 1);
    if (arr_va) wr32(arr_va, 0x00470001u);
    if (cnt_va) wr32(cnt_va, 1u);
    GTA4_RET_CDECL(c, 0u);
}
static void nv_GetMemoryInfo(CPU *c) {
    uint32_t info_va = GTA4_ARG(c, 1);
    if (info_va) {
        wr32(info_va + 4u,  GTA4_VRAM_KIB); /* dedicatedVideoMemory */
        wr32(info_va + 8u,  GTA4_VRAM_KIB); /* availableDedicatedVideoMemory */
        wr32(info_va + 12u, 0u);            /* systemVideoMemory */
        wr32(info_va + 16u, 1024u * 1024u); /* sharedSystemMemory */
        wr32(info_va + 20u, GTA4_VRAM_KIB); /* curAvailableDedicatedVideoMemory */
    }
    GTA4_RET_CDECL(c, 0u);
}

static void nv_QueryInterface(CPU *c) {
    uint32_t id = GTA4_ARG(c, 0);
    uint32_t fn = 0u;
    if (id == 0x0150E828u)      fn = g_nv_init_va;
    else if (id == 0xD22BDD7Eu) fn = g_nv_unload_va;
    else if (id == 0xE5AC921Fu) fn = g_nv_enum_va;
    else if (id == 0x077BDDF8u || id == 0x46FBEB03u) fn = g_nv_meminfo_va;
    GTA4_RET_CDECL(c, fn);
}

static void adl_MainControlCreate(CPU *c) { GTA4_RET_CDECL(c, 0); }
static void adl_MainControlDestroy(CPU *c){ GTA4_RET_CDECL(c, 0); }
static void adl_NumAdaptersGet(CPU *c) {
    uint32_t cnt_va = GTA4_ARG(c, 0);
    if (cnt_va) wr32(cnt_va, 1u);
    GTA4_RET_CDECL(c, 0);
}
static void adl_MemoryInfoGet(CPU *c) {
    uint32_t info_va = GTA4_ARG(c, 1);
    if (info_va) {
        wr32(info_va + 0u, 20u);             /* iSize */
        wr32(info_va + 4u, GTA4_VRAM_BYTES); /* iMemorySize (2048 MiB) */
        snprintf((char *)GTA4_PTR(info_va + 8u), 16, "LPDDR5X");
    }
    GTA4_RET_CDECL(c, 0);
}

/* DXGI Factory / Adapter */
static uint32_t g_dxgi_factory_vtbl = 0u;
static uint32_t g_dxgi_adapter_vtbl = 0u;

static void com_qi(CPU *c) {
    uint32_t this_va = GTA4_ARG(c, 0);
    uint32_t ppv_va  = GTA4_ARG(c, 2);
    if (ppv_va) wr32(ppv_va, this_va);
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void com_addref(CPU *c) {
    uint32_t this_va = GTA4_ARG(c, 0);
    uint32_t rc = rd32(this_va + 4u) + 1u;
    wr32(this_va + 4u, rc);
    GTA4_RET_STDCALL(c, 1, rc);
}
static void com_release(CPU *c) {
    uint32_t this_va = GTA4_ARG(c, 0);
    uint32_t rc = rd32(this_va + 4u);
    if (rc > 0u) rc--;
    wr32(this_va + 4u, rc);
    GTA4_RET_STDCALL(c, 1, rc);
}
static void com_notimpl_2(CPU *c) { GTA4_RET_STDCALL(c, 2, GTA4_E_NOTIMPL); }
static void com_notimpl_3(CPU *c) { GTA4_RET_STDCALL(c, 3, GTA4_E_NOTIMPL); }
static void com_notimpl_4(CPU *c) { GTA4_RET_STDCALL(c, 4, GTA4_E_NOTIMPL); }

static void dxgi_adapter_get_desc(CPU *c) {
    uint32_t desc_va = GTA4_ARG(c, 1);
    if (!desc_va) { GTA4_RET_STDCALL(c, 2, GTA4_E_INVALIDARG); return; }
    memset(GTA4_PTR(desc_va), 0, 292);
    (void)gta4_write_wstr_from_utf8(desc_va + 0u, 128u, "Adreno 740");
    wr32(desc_va + 256u, 0x5143u);          /* VendorId */
    wr32(desc_va + 260u, 0x0740u);          /* DeviceId */
    wr32(desc_va + 272u, GTA4_VRAM_BYTES);  /* DedicatedVideoMemory (2048 MiB) */
    wr32(desc_va + 276u, 0u);
    wr32(desc_va + 280u, 1024u * 1024u * 1024u);
    wr32(desc_va + 284u, 1u);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void dxgi_factory_enum_adapters(CPU *c) {
    uint32_t idx    = GTA4_ARG(c, 1);
    uint32_t pp_va  = GTA4_ARG(c, 2);
    if (idx != 0u) {
        if (pp_va) wr32(pp_va, 0u);
        GTA4_RET_STDCALL(c, 3, 0x887A0002u); /* DXGI_ERROR_NOT_FOUND */
        return;
    }
    uint32_t adp = gta4_com_alloc(8u);
    if (adp) { wr32(adp, g_dxgi_adapter_vtbl); wr32(adp + 4u, 1u); }
    if (pp_va) wr32(pp_va, adp);
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}

static void dxgi_CreateDXGIFactory(CPU *c) {
    uint32_t pp_va = GTA4_ARG(c, 1);
    if (!g_dxgi_adapter_vtbl) {
        gta4_shim_fn afns[10];
        for (int i = 0; i < 10; ++i) afns[i] = com_notimpl_3;
        afns[0] = com_qi; afns[1] = com_addref; afns[2] = com_release;
        afns[8] = dxgi_adapter_get_desc;
        g_dxgi_adapter_vtbl = gta4_com_build_vtable("IDXGIAdapter", NULL, afns, 10u);
    }
    if (!g_dxgi_factory_vtbl) {
        gta4_shim_fn ffns[12];
        for (int i = 0; i < 12; ++i) ffns[i] = com_notimpl_3;
        ffns[0] = com_qi; ffns[1] = com_addref; ffns[2] = com_release;
        ffns[7] = dxgi_factory_enum_adapters;
        g_dxgi_factory_vtbl = gta4_com_build_vtable("IDXGIFactory", NULL, ffns, 12u);
    }
    uint32_t fac = gta4_com_alloc(8u);
    if (fac) { wr32(fac, g_dxgi_factory_vtbl); wr32(fac + 4u, 1u); }
    if (pp_va) wr32(pp_va, fac);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

/* DirectDraw7 GetAvailableVidMem */
static uint32_t g_dd7_vtbl = 0u;

static void dd7_GetAvailableVidMem(CPU *c) {
    uint32_t total_va = GTA4_ARG(c, 2);
    uint32_t free_va  = GTA4_ARG(c, 3);
    if (total_va) wr32(total_va, GTA4_VRAM_BYTES);
    if (free_va)  wr32(free_va,  GTA4_VRAM_BYTES);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

static void dd_DirectDrawCreateEx(CPU *c) {
    uint32_t pp_va = GTA4_ARG(c, 1);
    if (!g_dd7_vtbl) {
        gta4_shim_fn fns[30];
        for (int i = 0; i < 30; ++i) fns[i] = com_notimpl_4;
        fns[0]  = com_qi;
        fns[1]  = com_addref;
        fns[2]  = com_release;
        fns[23] = dd7_GetAvailableVidMem;
        g_dd7_vtbl = gta4_com_build_vtable("IDirectDraw7", NULL, fns, 30u);
    }
    uint32_t dd = gta4_com_alloc(8u);
    if (dd) { wr32(dd, g_dd7_vtbl); wr32(dd + 4u, 1u); }
    if (pp_va) wr32(pp_va, dd);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
    (void)com_notimpl_2;
}

void gta4_offline_trilogy_reset(void) {
    memset(g_steam_cbs, 0, sizeof(g_steam_cbs));
    g_pending_stats_recv   = 0;
    g_pending_stats_stored = 0;
    g_steam_apps_obj       = 0u;
    g_steam_user_obj       = 0u;
    g_steam_user_stats_obj = 0u;
    g_steam_utils_obj      = 0u;
    g_steam_friends_obj    = 0u;
    g_steam_lang_va        = 0u;
    g_steam_persona_va     = 0u;
    g_steam_cb_buf_va      = 0u;
    g_rgsc_profile_name_va = 0u;
    memset(g_rgsc_objs, 0, sizeof(g_rgsc_objs));
    memset(g_rgsc_vtbls, 0, sizeof(g_rgsc_vtbls));
    memset(g_rgsc_slot_logged, 0, sizeof(g_rgsc_slot_logged));
    g_dxgi_factory_vtbl    = 0u;
    g_dxgi_adapter_vtbl    = 0u;
    g_dd7_vtbl             = 0u;

    pthread_mutex_lock(&g_stats_mtx);
    g_stats_loaded = 0;
    g_ach_count    = 0;
    g_stat_count   = 0;
    pthread_mutex_unlock(&g_stats_mtx);
}

/* ============================================================================
 * Public Registration Entry Point (dispatch.h contract)
 * ============================================================================ */
void gta4_register_steam_rgsc_shims(void) {
    /* Steamworks offline shims */
    gta4_register_import("steam_api.dll", "SteamAPI_Init",               st_SteamAPI_Init);
    gta4_register_import("steam_api.dll", "SteamAPI_Shutdown",           st_SteamAPI_Shutdown);
    gta4_register_import("steam_api.dll", "SteamAPI_RunCallbacks",       st_SteamAPI_RunCallbacks);
    gta4_register_import("steam_api.dll", "SteamAPI_RegisterCallback",   st_SteamAPI_RegisterCallback);
    gta4_register_import("steam_api.dll", "SteamAPI_UnregisterCallback", st_SteamAPI_UnregisterCallback);
    gta4_register_import("steam_api.dll", "SteamAPI_RestartAppIfNecessary", st_SteamAPI_RestartAppIfNecessary);
    gta4_register_import("steam_api.dll", "SteamAPI_IsSteamRunning",     st_SteamAPI_IsSteamRunning);
    gta4_register_import("steam_api.dll", "SteamApps",                   st_SteamApps);
    gta4_register_import("steam_api.dll", "SteamUser",                   st_SteamUser);
    gta4_register_import("steam_api.dll", "SteamUserStats",              st_SteamUserStats);
    gta4_register_import("steam_api.dll", "SteamUtils",                  st_SteamUtils);
    gta4_register_import("steam_api.dll", "SteamFriends",                st_SteamFriends);

    /* Offline RGSC profile & Trilogy episode unlocking */
    gta4_register_import("rgsc.dll", "Ordinal_1",              rgsc_GetInterface);
    gta4_register_import("rgsc.dll", "RGSC_Init",              rgsc_Init);
    gta4_register_import("rgsc.dll", "RGSC_Shutdown",          rgsc_Shutdown);
    gta4_register_import("rgsc.dll", "RGSC_Update",            rgsc_Update);
    gta4_register_import("rgsc.dll", "RGSC_IsSignedIn",        rgsc_IsSignedIn);
    gta4_register_import("rgsc.dll", "RGSC_IsOnline",          rgsc_IsOnline);
    gta4_register_import("rgsc.dll", "RGSC_GetProfileName",    rgsc_GetProfileName);
    gta4_register_import("rgsc.dll", "RGSC_IsEpisodeUnlocked", rgsc_IsEpisodeUnlocked);

    /* Dynamic GPU VRAM query stubs (2048 MiB, "Adreno 740") */
    g_nv_init_va    = gta4_register_com_method("NvAPI", "Initialize",       nv_Initialize);
    g_nv_unload_va  = gta4_register_com_method("NvAPI", "Unload",           nv_Unload);
    g_nv_enum_va    = gta4_register_com_method("NvAPI", "EnumPhysicalGPUs", nv_EnumPhysicalGPUs);
    g_nv_meminfo_va = gta4_register_com_method("NvAPI", "GetMemoryInfo",    nv_GetMemoryInfo);
    gta4_register_import("nvapi.dll", "nvapi_QueryInterface", nv_QueryInterface);

    gta4_register_import("atiadlxx.dll", "ADL_Main_Control_Create",           adl_MainControlCreate);
    gta4_register_import("atiadlxx.dll", "ADL_Main_Control_Destroy",          adl_MainControlDestroy);
    gta4_register_import("atiadlxx.dll", "ADL_Adapter_NumberOfAdapters_Get",  adl_NumAdaptersGet);
    gta4_register_import("atiadlxx.dll", "ADL_Adapter_MemoryInfo_Get",        adl_MemoryInfoGet);
    gta4_register_import("atiadlxy.dll", "ADL_Main_Control_Create",           adl_MainControlCreate);
    gta4_register_import("atiadlxy.dll", "ADL_Main_Control_Destroy",          adl_MainControlDestroy);
    gta4_register_import("atiadlxy.dll", "ADL_Adapter_NumberOfAdapters_Get",  adl_NumAdaptersGet);
    gta4_register_import("atiadlxy.dll", "ADL_Adapter_MemoryInfo_Get",        adl_MemoryInfoGet);

    gta4_register_import("dxgi.dll",  "CreateDXGIFactory",  dxgi_CreateDXGIFactory);
    gta4_register_import("dxgi.dll",  "CreateDXGIFactory1", dxgi_CreateDXGIFactory);
    gta4_register_import("ddraw.dll", "DirectDrawCreateEx", dd_DirectDrawCreateEx);
}
